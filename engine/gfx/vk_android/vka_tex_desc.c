// The texture and sampler pools as descriptor tables: registration, the per-draw ID lookups and their memo, views, samplers, pool reads (DM_VK_POOL_FB)
#include "vka_tex_int.h"
treg_ent *g_tpage[TREG_PAGES]; unsigned g_torigin[TREG_PAGES]; int g_ntreg;   // the texture registry (vka_treg.h)
// Remakes of images with a view format their list lacks, pending until a draw outside a pass (img_relist, below). Under g_tmu
static vkrl g_rl;
static _Atomic int g_rl_npend;   // g_rl.npend, read without the lock (0: nothing pending, the common case costs one load)
static int relist_waits(const vka_img *im, VkFormat v) {   // im waits to be remade with v in its list
    const vkrl_ent *e = g_rl.npend ? vkrl_find(&g_rl, im, im->serial, (uint32_t)v) : NULL; return e && e->state == VKRL_PENDING;
}
void relist_forget_locked(vka_img *im) {   // im is freed: its entries go with it (unref_locked)
    vkrl_forget(&g_rl, im); atomic_store_explicit(&g_rl_npend, g_rl.npend, memory_order_relaxed);
}

static VkImageViewType view_type(int target, uint32_t layers) {
    switch (target) {
    case NVN_TEXTURE_TARGET_1D: return VK_IMAGE_VIEW_TYPE_2D; case NVN_TEXTURE_TARGET_1D_ARRAY: return VK_IMAGE_VIEW_TYPE_2D_ARRAY;   // one-row 2D images (img_create)
    case NVN_TEXTURE_TARGET_3D: return VK_IMAGE_VIEW_TYPE_3D;
    case NVN_TEXTURE_TARGET_2D_ARRAY: case NVN_TEXTURE_TARGET_2D_MULTISAMPLE_ARRAY: return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    case NVN_TEXTURE_TARGET_CUBEMAP: return layers >= 6 ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    case NVN_TEXTURE_TARGET_CUBEMAP_ARRAY: return layers >= 12 ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    default: return VK_IMAGE_VIEW_TYPE_2D;
    }
}
static void dirty(int **list, int *n, int *cap, uint8_t **flag, int nslots, int id);
int *g_tdirty, g_ntd, g_tdcap; uint8_t *g_tdflag;
static int g_gpu_end;   // highest representable Vulkan pool slot registered, plus one
unsigned redirty_ids(vka_img *im) {   // the texture IDs registered with im's texture, written again at this submission (caller holds g_tmu)
    unsigned nid = 0;
    for (int i = 0; i < g_ntreg; i++) {
        const treg_ent *t = treg_at(i); int id = treg_id(i);
        if (!t->t.serial || id >= TREG_GPU) continue;
        smap_ent *e = map_get(t->t.serial);
        if (e && e->im == im) { dirty(&g_tdirty, &g_ntd, &g_tdcap, &g_tdflag, TREG_GPU, id); nid++; }
    }
    return nid;
}

// report the format actually bound after format-list fallback; neither the registration nor the shader's requested class is sufficient to choose a sampler.
static VkImageView image_view(vka_img *im, VkFormat fmt, VkImageViewType type, VkImageAspectFlags asp, uint32_t level, uint32_t nlevels, uint32_t layer, uint32_t nlayers, const VkComponentMapping *swz, int strict, VkFormat *actual) {
    VkComponentMapping id = {0}; if (!swz) swz = &id;
    pthread_mutex_lock(&g_tmu);
    int listed = img_lists(im, fmt) || fmt == raw_unorm_twin(im->f.vk);
    if (!listed) {   // a format outside the image's format list (img_create): its own format instead; the pair is learned for the images made from now on (Learned view formats)
        int learned = 0;   // (only uncompressed colour formats of one texel size: vl_learn checks the pair)
        if (im->f.kind <= 2 && !compressed(&im->f)) { pthread_mutex_lock(&g_vlmu); learned = vl_learn(im->f.vk, fmt, im->rsc ? (uint32_t)im->d.width : im->w, im->rsc ? (uint32_t)im->d.height : im->h); /* by the texture's size for a scaled image (DM_RES_SCALE) */ pthread_mutex_unlock(&g_vlmu); }
        if (learned)
            VLOG("image VkFormat %d (NVN %#x, %ux%u) asked for a view as VkFormat %d, which its format list does not have: viewed in its own format; learned (images of this format and size made from now on, and in the next runs, take it)", im->f.vk, im->d.format, im->w, im->h, fmt);
        else { static struct { VkFormat a, b; } seen[32]; static int ns; int k = 0;
            while (k < ns && !(seen[k].a == im->f.vk && seen[k].b == fmt)) k++;
            if (k == ns && ns < 32 && !relist_waits(im, fmt)) { seen[ns].a = im->f.vk; seen[ns++].b = fmt;   // (not while the image waits to be remade with it: img_relist)
                VRED("image VkFormat %d (NVN %#x, %ux%u) asked for a view as VkFormat %d, which its format list does not have: viewed in its own format%s", im->f.vk, im->d.format, im->w, im->h, fmt,
                     VKA_ENV("DM_VK_VIEW_LEARN", 1) ? " (an image made before the pair was learned, or the table is full)" : " (DM_VK_VIEW_LEARN=0)"); } }
        if (strict) { pthread_mutex_unlock(&g_tmu); return VK_NULL_HANDLE; }
        fmt = im->f.vk;
    }
    if (actual) *actual = fmt;   // also on a view cache hit
    // Moved to the front when found: an image shared by many textures (one storage, many views) has a long list, and the draws ask for the same few views again and again
    for (view_ent **pv = &VIEWS(im), *v; (v = *pv); pv = &v->next)
        if (v->f == fmt && v->t == type && v->asp == asp && v->l0 == level && v->nl == nlevels && v->a0 == layer && v->na == nlayers && !memcmp(&v->swz, swz, sizeof *swz)) {
            if (pv != &VIEWS(im)) { *pv = v->next; v->next = VIEWS(im); VIEWS(im) = v; }
            pthread_mutex_unlock(&g_tmu); return v->v; }
    // A view in a format without storage use (an sRGB twin, or the image's own format when its storage use comes through a listed format: EXTENDED_USAGE, img_create)
    // leaves storage out; a view in another format that has it (R32_UINT over RGB9E5, R11G11B10 or RGBA8, bound as a shader image) keeps it (vka_fmtlist.h vkfl_view_usage)
    _Static_assert(VKFL_USAGE_STORAGE == VK_IMAGE_USAGE_STORAGE_BIT && VKFL_FEAT_STORAGE_IMAGE == VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT, "vka_fmtlist.h usage bits");
    VkImageViewUsageCreateInfo vu = {VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, .usage = vkfl_view_usage(im->usage, feats(fmt))};
    VkImageViewCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .pNext = vu.usage != im->usage ? &vu : NULL, .image = im->img, .viewType = type, .format = fmt, .components = *swz, .subresourceRange = {asp, level, nlevels, layer, nlayers}};
    VkImageView view = VK_NULL_HANDLE; VkResult r = vk.vkCreateImageView(V.dev, &ci, NULL, &view);
    if (r) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VRED("image view of serial %llu format %d type %d levels %u+%u layers %u+%u: %d", (unsigned long long)im->serial, fmt, type, level, nlevels, layer, nlayers, r); }
    else { view_ent *v = malloc(sizeof *v); *v = (view_ent){VIEWS(im), view, fmt, type, asp, level, nlevels, layer, nlayers, *swz}; VIEWS(im) = v; }
    pthread_mutex_unlock(&g_tmu);
    return view;
}
VkImageView vka_view(vka_img *im, VkFormat fmt, VkImageViewType type, VkImageAspectFlags asp, uint32_t level, uint32_t nlevels, uint32_t layer, uint32_t nlayers, const VkComponentMapping *swz) {
    return image_view(im, fmt, type, asp, level, nlevels, layer, nlayers, swz, 0, NULL);
}

// ---------- Descriptor tables ----------
// One update-after-bind set: binding 0 the texture pool (sampled images, up to 2^20), 1 the sampler pool (up to 4096), 2 images (storage). A registration writes its slot at the next
// submission. Nothing draws yet, so no command buffer holds the set while it is written
samp_par *g_sreg; int g_nsreg;
int *g_sdirty; int g_nsd, g_sdcap;
uint8_t *g_sdflag;
static VkDescriptorSetLayout g_dsl; static VkDescriptorPool g_dpool; VkDescriptorSet g_set;
uint32_t g_ntex_slots, g_nsamp_slots, g_nimg_slots;
typedef struct { samp_par p; VkSampler s; } samp_ent; static samp_ent *g_samp; static int g_nsamp;
static VkSampler (*g_sres)[2]; static int g_nsres;   // registered sampler and its nearest-only variant, found once per registration
static VkImageView g_null_view;

// ---------- Texture pool reads (DM_VK_POOL_FB) ----------
// A shader whose texture handle the translator could not trace to a slot reads the pool (set 1 binding 0) at an ID the host never sees: agl / gsys lit materials read their
// lightmaps from handles in material records in a storage buffer. A pool slot names only an image already made (write_tex), and no draw binds those textures, so they were
// never made (Ocarina of Time's black walls in Link's house); making an image for every registered texture instead (DM_VK_EAGER_TEX=1) made 6,000 images, 3-4.5 GiB, and
// Android's low-memory killer closed the game (issue #97). Here the GPU reports the IDs it reads: every module made carries vka_spv_pool_fb's code (vka_shader.c hook), which
// sets bit id of a 2^20-bit bitmap (set VKA_POOL_FB_SET binding VKA_POOL_FB_BINDING, a set of its own) before each pool read. Each submission with a draw or dispatch that reads the pool ends with the
// bitmap's first ceil(registered IDs / 8) bytes copied into a host-visible ring slot and then, behind a barrier, the bitmap cleared (vka_tex_pfb_commit); the next vka_tex_prepare after that
// submission's fence takes the slot (pfb_consume_locked). An ID read whose slot holds the null view is written again at this submission with its image made (PFB_WANT:
// write_tex makes it, as a draw's first use would); an ID read whose slot names its image stamps that image used (last_frame, last_fence), so the image cache's LRU prune
// treats pool reads as uses. An image no longer read goes as any other; its slot gets the null view, and a later read makes it again (one frame of the null view). A
// texture first read through the pool reads 0 for the frame that reports it. Memory: the bitmap 128 KiB and the ring 8 x 128 KiB of host-visible memory, a byte per ID.
// The bitmap has a set of its own, bound with the pool's set in one call: in the pool's set (as binding 3 after its 2^20 sampled images, 2^12 samplers and 2^16 storage
// images) Qualcomm's driver never wrote it (0x8034a02c: no bit in 3,602 readbacks; the probe pfbbisect: not written beside 2^20 sampled images, written beside 2^19 or
// fewer, and written in another set), while Turnip did.
// DM_VK_POOL_FB (restart): 1 (default) on, 0 off (the pool's reads name only images made otherwise, as 0.2.2-0.2.7). Pixel modules get early
// depth tests. Needs fragmentStoresAndAtomics and update-after-bind storage buffers beyond set 0's
// (a vertex-pipeline module also vertexPipelineStoresAndAtomics, else it reports nothing). Idea and bitmap layout after Anka Native's texture-use feedback (MIT, copyright 2026
// seedds and 2026 EddizEge), which needs a library built with it; here no library change
enum { PFB_BYTES = 1 << 17, PFB_RING = 8, PFB_WANT = 1, PFB_NULL = 2, PFB_MADE = 4 };
static _Atomic int g_pfb = -1;   // -1 not decided; 0 off; 1 on (the bitmap and the ring made)
static vka_span g_pfb_map, g_pfb_ring;
static VkDescriptorSetLayout g_pfb_dsl; static VkDescriptorPool g_pfb_dpool; static VkDescriptorSet g_pfb_set;   // the bitmap's set (made in bindless_init)
static struct { uint64_t fence; uint32_t n; int busy; } g_pfb_r[PFB_RING];   // (under g_tmu)
static _Atomic int g_pfb_any;   // the submission being recorded has a draw or dispatch that reads the pool
static uint8_t *g_pfb_st;   // (under g_tmu) per texture ID: PFB_WANT, PFB_NULL (its slot was last written with the null view)
static uint64_t g_pfb_nrb, g_pfb_skip, g_pfb_hits, g_pfb_wants, g_pfb_made, g_pfb_made_b, g_pfb_again, g_pfb_logged;   // (under g_tmu)
static int pfb_avail(void) {
    int v = atomic_load(&g_pfb);
    if (v >= 0) return v;
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mu);
    if ((v = atomic_load(&g_pfb)) >= 0) { pthread_mutex_unlock(&mu); return v; }
    v = VKA_ENV("DM_VK_POOL_FB", 1) != 0 && V.dev && V.uab;
    if (v && !V.fstores) { VRED("texture pool reads: the device has no fragmentStoresAndAtomics: pool reads are not reported (a texture read only through the pool is not made)"); v = 0; }
    if (v) {
        VkPhysicalDeviceVulkan12Properties p12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES};
        VkPhysicalDeviceProperties2 p2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &p12}; vk.vkGetPhysicalDeviceProperties2(V.pd, &p2);
        if (p12.maxPerStageDescriptorUpdateAfterBindStorageBuffers <= DMSH_VK_STAGE_BINDINGS || p12.maxDescriptorSetUpdateAfterBindStorageBuffers <= DMSH_VK_STAGE_BINDINGS) {
            VRED("texture pool reads: %u / %u update-after-bind storage buffers a stage / a layout leave no room beside set 0's: pool reads are not reported",
                 p12.maxPerStageDescriptorUpdateAfterBindStorageBuffers, p12.maxDescriptorSetUpdateAfterBindStorageBuffers); v = 0; }
        else if (V.props.limits.maxBoundDescriptorSets <= VKA_POOL_FB_SET) { VRED("texture pool reads: %u descriptor sets a pipeline: no room for the bitmap's set; pool reads are not reported", V.props.limits.maxBoundDescriptorSets); v = 0; }
    }
    if (v) {
        VkDeviceSize al = V.sb_align > 256 ? V.sb_align : 256;
        uint8_t *st = calloc(1u << 20, 1);
        if (!st || !vka_static(PFB_BYTES, al, &g_pfb_map) || !vka_static((VkDeviceSize)PFB_BYTES * PFB_RING, al, &g_pfb_ring)) { free(st); VRED("texture pool reads: no memory for the bitmap: not reported"); v = 0; }
        else {
            memset(g_pfb_map.ptr, 0, PFB_BYTES); memset(g_pfb_ring.ptr, 0, (size_t)PFB_BYTES * PFB_RING); g_pfb_st = st;
            // The bitmap's set (set VKA_POOL_FB_SET of every pipeline layout), written once: made here, at device init, before any module or pipeline layout
            VkDescriptorSetLayoutBinding fb = {VKA_POOL_FB_BINDING, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_ALL, NULL};
            VkDescriptorSetLayoutCreateInfo fli = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &fb};
            VkDescriptorPoolSize fps = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
            VkDescriptorPoolCreateInfo fpi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &fps};
            VkDescriptorSetAllocateInfo fai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorSetCount = 1, .pSetLayouts = &g_pfb_dsl};
            VkResult r;
            if ((r = vk.vkCreateDescriptorSetLayout(V.dev, &fli, NULL, &g_pfb_dsl)) || (r = vk.vkCreateDescriptorPool(V.dev, &fpi, NULL, &g_pfb_dpool)) ||
                ((fai.descriptorPool = g_pfb_dpool), (r = vk.vkAllocateDescriptorSets(V.dev, &fai, &g_pfb_set)))) {
                VRED("texture pool reads: the bitmap's descriptor set: %d; pool reads are not reported", r); g_pfb_set = VK_NULL_HANDLE; v = 0;
            } else {
                VkDescriptorBufferInfo bi = {g_pfb_map.buf, g_pfb_map.off, PFB_BYTES};
                VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_pfb_set, .dstBinding = VKA_POOL_FB_BINDING, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi};
                vk.vkUpdateDescriptorSets(V.dev, 1, &w, 0, NULL);
            }
        }
        if (v) VLOG("texture pool reads: the GPU reports the texture IDs shaders read through the pool (a bitmap in descriptor set %d); their images are made when read and kept while read (DM_VK_POOL_FB=0 off)", VKA_POOL_FB_SET);
    }
    atomic_store(&g_pfb, v);
    pthread_mutex_unlock(&mu);
    return v;
}
unsigned vka_tex_pfb_flags(void) {
    if (!pfb_avail()) return 0;
    return (V.vstores ? VKA_PFB_VTX_STORES : 0u) | VKA_PFB_EARLY;
}
void vka_tex_pfb_draw(void) { if (atomic_load_explicit(&g_pfb, memory_order_relaxed) > 0) atomic_store_explicit(&g_pfb_any, 1, memory_order_relaxed); }
void vka_tex_pfb_commit(VkCommandBuffer cb, uint64_t fence) {
    if (!cb || atomic_load(&g_pfb) <= 0 || !atomic_exchange(&g_pfb_any, 0)) return;
    pthread_mutex_lock(&g_tmu);
    uint32_t n = (uint32_t)(((uint64_t)g_gpu_end + 31) / 32 * 4), k = PFB_RING; if (n > PFB_BYTES) n = PFB_BYTES;
    for (uint32_t i = 0; i < PFB_RING && k == PFB_RING; i++) if (!g_pfb_r[i].busy) k = i;
    if (!n || k == PFB_RING) { g_pfb_skip++; atomic_store(&g_pfb_any, 1); pthread_mutex_unlock(&g_tmu); return; }   // (every slot waiting: the bits stay for the next submission's copy)
    g_pfb_r[k].fence = fence; g_pfb_r[k].n = n; g_pfb_r[k].busy = 1;
    pthread_mutex_unlock(&g_tmu);
    VkMemoryBarrier b0 = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT};
    vk.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &b0, 0, NULL, 0, NULL);
    VkBufferCopy c = {g_pfb_map.off, g_pfb_ring.off + (VkDeviceSize)k * PFB_BYTES, n}; vk.vkCmdCopyBuffer(cb, g_pfb_map.buf, g_pfb_ring.buf, 1, &c);
    // The fill writes what the copy reads (a write-after-read hazard): without this barrier Vulkan lets the two transfers run in any order (a spec fix; Qualcomm's driver
    // reading no IDs has another cause, peanuts-docs/reference/rendering.md "Texture pool reads report nothing on Qualcomm's driver")
    VkMemoryBarrier bm = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT};
    vk.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &bm, 0, NULL, 0, NULL);
    vk.vkCmdFillBuffer(cb, g_pfb_map.buf, g_pfb_map.off, PFB_BYTES, 0);
    VkMemoryBarrier b1 = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_HOST_READ_BIT};
    vk.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &b1, 0, NULL, 0, NULL);
}
static void dirty(int **list, int *n, int *cap, uint8_t **flag, int nslots, int id);
// Texture ID id was read through the pool (caller holds g_tmu)
static void pfb_hit(int id, uint64_t frame, uint64_t fence) {
    if (id <= 0 || (uint32_t)id >= g_ntex_slots) return;
    const treg_ent *e = treg_lookup(id);
    if (!e->t.serial || e->img || (e->t.pool && e->pgen && !nvn_pool_registration_live(&e->t, e->pgen))) return;   // (a storage image's ID is another table; a finalized pool's: null)
    g_pfb_hits++;
    smap_ent *se = map_get(e->t.serial); vka_img *im = se ? se->im : NULL;
    if (im) { if (im->last_frame < frame) im->last_frame = frame; if (im->last_fence < fence) im->last_fence = fence; }
    if (im && !(g_pfb_st[id] & PFB_NULL)) return;   // (its slot names its image)
    if (!(g_pfb_st[id] & PFB_WANT)) { g_pfb_st[id] |= PFB_WANT; g_pfb_wants++; }
    dirty(&g_tdirty, &g_ntd, &g_tdcap, &g_tdflag, 1 << 20, id);
}
void pfb_consume_locked(void) {
    if (atomic_load(&g_pfb) <= 0) return;
    uint64_t done = vka_done(), frame = vka_frame(), fence = vka_fence_last();
    for (int k = 0; k < PFB_RING; k++) {
        if (!g_pfb_r[k].busy || g_pfb_r[k].fence > done) continue;
        const uint32_t *wd = (const uint32_t *)(g_pfb_ring.ptr + (size_t)k * PFB_BYTES);
        for (uint32_t i = 0, nw = g_pfb_r[k].n / 4; i < nw; i++)
            for (uint32_t x = wd[i]; x; x &= x - 1) pfb_hit((int)(i * 32 + (uint32_t)__builtin_ctz(x)), frame, fence);
        g_pfb_r[k].busy = 0; g_pfb_nrb++;
    }
    if (g_pfb_nrb >= g_pfb_logged + 1800 || (g_pfb_nrb && !g_pfb_logged)) {
        g_pfb_logged = g_pfb_nrb;
        VLOG("texture pool reads: %llu readbacks (%llu put off, every slot waiting), %llu IDs read in them, %llu slots made for a read (%llu images made, %.1f MiB, %llu of them for an ID made before: evicted and read again)",
             (unsigned long long)g_pfb_nrb, (unsigned long long)g_pfb_skip, (unsigned long long)g_pfb_hits, (unsigned long long)g_pfb_wants, (unsigned long long)g_pfb_made, g_pfb_made_b / 1048576.0, (unsigned long long)g_pfb_again);
    }
}

static void bindless_init_once(void);
// once, from any thread (was a flag read on the replay thread alone): vka_tex_bindless_ready below
void bindless_init(void) { static pthread_once_t once = PTHREAD_ONCE_INIT; pthread_once(&once, bindless_init_once); }
static void bindless_init_once(void) {
    if (!V.uab) { VRED("no update-after-bind descriptor indexing: the texture and sampler pools have no tables"); return; }
    VkPhysicalDeviceVulkan12Properties p12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES};
    VkPhysicalDeviceProperties2 p2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &p12}; vk.vkGetPhysicalDeviceProperties2(V.pd, &p2);
#define MIN(a, b) ((a) < (b) ? (a) : (b))
    // Every pipeline layout holds this set beside set 0, whose combined image samplers and storage images count against the same limits: RESERVE of each is left to set 0
    // (a stage's set-0 range is DMSH_VK_STAGE_BINDINGS bindings; 5 graphics stages)
    enum { RESERVE = 5 * DMSH_VK_STAGE_BINDINGS };
#define HEAD(lim) ((lim) > 2 * RESERVE ? (lim) - RESERVE : (lim) / 2)
    g_ntex_slots = MIN(1u << 20, HEAD(MIN(p12.maxDescriptorSetUpdateAfterBindSampledImages, p12.maxPerStageDescriptorUpdateAfterBindSampledImages)));
    // sampler descriptor table sized for every pool's span, not just one; general fix (Three Houses), not Peanuts-specific. DM_VK_SAMP_SLOTS is a comparison switch.
    // 4096 was one pool's worth; a game whose command buffers bind more than one sampler pool gets each later pool its own base above the first (nvn_dpool.c dpool_add), so the
    // table has to hold every pool's span, not just one. 32768 covers the sampler registration arrays' own size (gpb_reg_samp, vka_tex.c: "id >= 4096 * 8"), still capped by
    // the device's own reported limit through HEAD(MIN(...)) below (Fire Emblem: Three Houses: a 3,856-entry scene pool plus a 4,096-entry UI pool overflowed the old 4096 cap at ID 4352;
    // Dark Souls Remastered: 12 sampler pools of 2,304 entries, IDs to 27,647, overflowed the 16,384 cap at pool 8, and every sampler above it sampled through the default clamp sampler)
    g_nsamp_slots = MIN((uint32_t)VKA_ENV("DM_VK_SAMP_SLOTS", 4096 * 8), HEAD(MIN(p12.maxDescriptorSetUpdateAfterBindSamplers, p12.maxPerStageDescriptorUpdateAfterBindSamplers)));   // (DM_VK_SAMP_SLOTS=4096: the one-pool table, 16384: the table before Dark Souls Remastered, for comparison)
    g_nimg_slots = MIN(1u << 16, HEAD(MIN(p12.maxDescriptorSetUpdateAfterBindStorageImages, p12.maxPerStageDescriptorUpdateAfterBindStorageImages)));
#undef HEAD
#undef MIN
    VkDescriptorSetLayoutBinding b[4] = {{0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, g_ntex_slots, VK_SHADER_STAGE_ALL, NULL}, {1, VK_DESCRIPTOR_TYPE_SAMPLER, g_nsamp_slots, VK_SHADER_STAGE_ALL, NULL},
                                         {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, g_nimg_slots, VK_SHADER_STAGE_ALL, NULL}};
    VkDescriptorBindingFlags bf = VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT | VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT, bfs[4] = {bf, bf, bf, 0};
    VkDescriptorPoolSize ps[4] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, g_ntex_slots}, {VK_DESCRIPTOR_TYPE_SAMPLER, g_nsamp_slots}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, g_nimg_slots}};
    uint32_t nb = g_nimg_slots ? 3 : 2;
    int pfb = pfb_avail();   // (the pool reads' bitmap has a set of its own, made with it: "Texture pool reads")
    VkDescriptorSetLayoutBindingFlagsCreateInfo bfi = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO, .bindingCount = nb, .pBindingFlags = bfs};
    VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .pNext = &bfi, .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT, .bindingCount = nb, .pBindings = b};
    VkDescriptorPoolCreateInfo pi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT, .maxSets = 1, .poolSizeCount = nb, .pPoolSizes = ps};
    VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorSetCount = 1, .pSetLayouts = &g_dsl};
    VkResult r;
    if ((r = vk.vkCreateDescriptorSetLayout(V.dev, &li, NULL, &g_dsl)) || (r = vk.vkCreateDescriptorPool(V.dev, &pi, NULL, &g_dpool)) || ((ai.descriptorPool = g_dpool), (r = vk.vkAllocateDescriptorSets(V.dev, &ai, &g_set)))) {
        VRED("bindless set (%u textures, %u samplers, %u images): %d", g_ntex_slots, g_nsamp_slots, g_nimg_slots, r); g_set = VK_NULL_HANDLE; return; }
    VLOG("bindless tables: %u textures, %u samplers, %u images (update after bind)%s", g_ntex_slots, g_nsamp_slots, g_nimg_slots, pfb ? "; the pool reads' bitmap in a set of its own" : "");
}
VkDescriptorSet vka_bindless_set(void) { return g_set; }
uint32_t vka_bindless_tex_slots(void) { return g_set ? g_ntex_slots : 0; }   // the sampled table's length (vka_shader.c tabpool clamps the IDs a module loads to it)
VkDescriptorSetLayout vka_bindless_layout(void) { return g_dsl; }
// the tables made before the first pipeline layout (vka_pso.c layout_slow). They were made at the first frame's textures (vka_tex_prepare), so a layout made
// before the game's first frame (the startup prewarm, the preparing step) had set 0 alone: another layout than the same shaders' at a draw of a later run, and the
// pipelines and shader parts compiled with it were never found in the driver's cache again (Super Mario Odyssey, 2026-11-20: 9 of 267 fetches in the run after the
// one that prepared them)
void vka_tex_bindless_ready(void) { if (V.dev) bindless_init(); }
VkDescriptorSetLayout vka_pfb_layout(void) { return atomic_load(&g_pfb) > 0 ? g_pfb_dsl : VK_NULL_HANDLE; }
VkDescriptorSet vka_pfb_set(void) { return atomic_load(&g_pfb) > 0 ? g_pfb_set : VK_NULL_HANDLE; }

static void dirty(int **list, int *n, int *cap, uint8_t **flag, int nslots, int id) {
    if (!*flag) *flag = calloc((size_t)nslots, 1);
    if ((*flag)[id]) return;
    (*flag)[id] = 1;
    if (*n == *cap) { *cap = *cap ? *cap * 2 : 256; *list = realloc(*list, (size_t)*cap * sizeof **list); }
    (*list)[(*n)++] = id;
}
static void treg(int id, const tex_t *t, const view_t *v, int img) {
    if (id <= 0) return;
    pthread_mutex_lock(&g_tmu);
    treg_ent *e = treg_add(id);
    if (!e) { pthread_mutex_unlock(&g_tmu); VRED_ONCE("cannot allocate texture registration %d", id); return; }
    // NULL registration clears the ID; general fix (MK8D), not Peanuts-specific.
    // A NULL texture clears the ID: its slot reads the null view, every lookup sees it unregistered (serial 0). Mario Kart 8 Deluxe
    // registers NULL into its texture pool at the title screen
    if (!t) {
        static _Atomic int n; if (!atomic_exchange(&n, 1)) VLOG("texture ID %d registered with no texture (a %s registration of NULL): the ID is cleared, its slot the null view", id, img ? "RegisterImage" : "RegisterTexture");
        memset(e, 0, sizeof *e);
    } else { e->t = *t; e->has_v = v != NULL; if (v) e->v = *v; e->img = (uint8_t)img; e->pgen = nvn_pool_live(t->pool, NULL, NULL); }
    if (id >= TREG_GPU) { pthread_mutex_unlock(&g_tmu); return; }   // directly bound; not addressable in Vulkan set 1
    if (g_gpu_end <= id) g_gpu_end = id + 1;
    dirty(&g_tdirty, &g_ntd, &g_tdcap, &g_tdflag, 1 << 20, id);
    if (!g_tver) g_tver = calloc(1 << 20, sizeof *g_tver);
    if (g_tver) atomic_fetch_add_explicit(&g_tver[id], 1, memory_order_release);
    if (!g_tisbuf) g_tisbuf = calloc(1 << 20, 1);
    if (g_tisbuf) atomic_store_explicit(&g_tisbuf[id], t && (v && v->set_target ? v->target : t->d.target) == NVN_TEXTURE_TARGET_BUFFER, memory_order_release);
    pthread_mutex_unlock(&g_tmu);
}
int vka_tex_id_is_buffer(int id) {   // The lock-free flag table covers the GPU-addressable range.
    if (id >= TREG_GPU) {
        pthread_mutex_lock(&g_tmu);
        const treg_ent *e = treg_lookup(id);
        int isbuf = e->t.serial && (e->has_v && e->v.set_target ? e->v.target : e->t.d.target) == NVN_TEXTURE_TARGET_BUFFER;
        pthread_mutex_unlock(&g_tmu); return isbuf;
    }
    return id > 0 && id < (1 << 20) && g_tisbuf && atomic_load_explicit(&g_tisbuf[id], memory_order_acquire);
}
void gpb_reg_tex(int id, const tex_t *t, const view_t *v) { treg(id, t, v, 0); }
void gpb_reg_image(int id, const tex_t *t, const view_t *v) { treg(id, t, v, 1); }
void gpb_reg_samp(int id, const samp_par *p) {
    if (id < 0 || id >= 4096 * 8) return;   // 32,768 sampler IDs, every pool's span (bindless_init_once)
    pthread_mutex_lock(&g_tmu);
    if (id >= g_nsreg) { int n = g_nsreg ? g_nsreg : 256; while (n <= id) n *= 2; g_sreg = realloc(g_sreg, (size_t)n * sizeof *g_sreg); memset(g_sreg + g_nsreg, 0, (size_t)(n - g_nsreg) * sizeof *g_sreg); g_nsreg = n; }
    if (id < g_nsres) memset(g_sres[id], 0, sizeof g_sres[id]);   // invalidate both variants
    g_sreg[id] = *p; dirty(&g_sdirty, &g_nsd, &g_sdcap, &g_sdflag, 4096 * 8, id);
    // DM_VK_SAMP_LOG=1 (diagnostic, live): every sampler registration (ID with its pool's base, NVN wrap modes, filters, lod range), to tell a slot the game registers again from one it never changes
    if (VKA_ENV("DM_VK_SAMP_LOG", 0)) VLOG("sampler registered: ID %d wrap %d,%d,%d filter min %d mag %d lod %g..%g aniso %g compare %d", id, p->ws, p->wt, p->wr, p->minf, p->magf, p->lod_min, p->lod_max, p->aniso, p->cmp_mode);
    if (!g_sver) g_sver = calloc(4096 * 8, sizeof *g_sver);
    if (g_sver) atomic_fetch_add_explicit(&g_sver[id], 1, memory_order_release);
    pthread_mutex_unlock(&g_tmu);
}
void gpb_set_tex_pool_n(int n) { (void)n; }

static VkSamplerAddressMode wrap(int w) {
    switch (w) {
    case NVN_WRAP_MODE_REPEAT: return VK_SAMPLER_ADDRESS_MODE_REPEAT; case NVN_WRAP_MODE_MIRRORED_REPEAT: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case NVN_WRAP_MODE_CLAMP_TO_BORDER: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    case NVN_WRAP_MODE_MIRROR_CLAMP: case NVN_WRAP_MODE_MIRROR_CLAMP_TO_EDGE: case NVN_WRAP_MODE_MIRROR_CLAMP_TO_BORDER: return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
    default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    }
}
VkSampler sampler_of(const samp_par *p) {
    for (int i = 0; i < g_nsamp; i++) if (!memcmp(&g_samp[i].p, p, sizeof *p)) return g_samp[i].s;
    // direct descriptors use these sampler objects too, even when no bindless sampler table was allocated.
    if ((uint32_t)g_nsamp >= V.props.limits.maxSamplerAllocationCount) { VRED_ONCE("guest sampler cache reached the device sampler limit (%u)", V.props.limits.maxSamplerAllocationCount); return VK_NULL_HANDLE; }
    int mip = p->minf >= NVN_MIN_FILTER_NEAREST_MIPMAP_NEAREST;
    float aniso = p->aniso > 1 ? (p->aniso < V.props.limits.maxSamplerAnisotropy ? p->aniso : V.props.limits.maxSamplerAnisotropy) : 1;
    float bias = p->lod_bias, bl = V.props.limits.maxSamplerLodBias; if (bias > bl) bias = bl; if (bias < -bl) bias = -bl;
    int white = p->border[0] > 0.5f && p->border[3] > 0.5f, opaque = p->border[3] > 0.5f;
    VkSamplerCreateInfo ci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = p->magf == NVN_MAG_FILTER_LINEAR ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .minFilter = p->minf == NVN_MIN_FILTER_LINEAR || p->minf == NVN_MIN_FILTER_LINEAR_MIPMAP_NEAREST || p->minf == NVN_MIN_FILTER_LINEAR_MIPMAP_LINEAR ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .mipmapMode = p->minf == NVN_MIN_FILTER_NEAREST_MIPMAP_LINEAR || p->minf == NVN_MIN_FILTER_LINEAR_MIPMAP_LINEAR ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = wrap(p->ws), .addressModeV = wrap(p->wt), .addressModeW = wrap(p->wr), .mipLodBias = bias,
        .anisotropyEnable = aniso > 1, .maxAnisotropy = aniso, .compareEnable = p->cmp_mode == NVN_COMPARE_MODE_COMPARE_R_TO_TEXTURE,
        .compareOp = p->cmp_func >= 1 && p->cmp_func <= 8 ? (VkCompareOp)(p->cmp_func - 1) : VK_COMPARE_OP_NEVER,
        .minLod = p->lod_min, .maxLod = mip ? p->lod_max : (p->lod_min < 0.25f ? 0.25f : p->lod_min),
        .borderColor = white ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE : opaque ? VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK};
    // Reduction: a filtered sample takes the min or max of the texels it covers instead of their weighted average (NVN 1 min, 2 max: Vulkan's own numbers).
    // samplerFilterMinmax guarantees it for the depth formats and R32_SFLOAT among others (Vulkan 1.2, "Required Format Support"), the formats depth pyramids use
    VkSamplerReductionModeCreateInfo red = {VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO, .reductionMode = (VkSamplerReductionMode)p->reduction};
    if (p->reduction == 1 || p->reduction == 2) {
        if (V.minmax) ci.pNext = &red;
        else VRED_ONCE("sampler reduction mode %d not applied: the device has no samplerFilterMinmax", p->reduction);
    } else if (p->reduction) VRED_ONCE("sampler reduction mode %d not applied: not an NVN reduction mode", p->reduction);
    VkSampler s = VK_NULL_HANDLE;
    if (vk.vkCreateSampler(V.dev, &ci, NULL, &s)) return VK_NULL_HANDLE;
    g_samp = realloc(g_samp, (size_t)(g_nsamp + 1) * sizeof *g_samp); g_samp[g_nsamp++] = (samp_ent){*p, s};
    return s;
}
static VkComponentSwizzle swz1(int n) { return n >= 0 && n <= 5 ? (VkComponentSwizzle)(n + 1) : VK_COMPONENT_SWIZZLE_IDENTITY; }   // NVN ZERO ONE R G B A = Vulkan's minus 1

// The view a registered texture ID stands for: its view_t (levels, layers, format, target, swizzle, depth-stencil mode) over the texture's image. vt: the view type, or -1 for
// the registration's own target; storage: a storage image view (no sRGB decode, no swizzle)
// The attachments of the open render pass (vka_draw.c rp_begin): a sampled view of the same image whose levels start below an attached level and include it is cut to the
// levels below (nvn_mtl.m fb_prepare, "Mip-chain pass sampling the level it renders" in peanuts-docs/reference/rendering.md). DKB fills its environment cube's mip chain level by level,
// each drawn from the one above through a view of the whole chain; sampling the attached level is a feedback loop Vulkan leaves undefined (on Adreno: NaN texels, which bloom
// spread into white blotches and black speckles over the whole level)
static vka_img *g_fb_im[9]; static uint32_t g_fb_lv[9]; static int g_nfb;
void vka_tex_feedback(vka_img *const *ims, const uint32_t *levels, int n) { g_nfb = n > 9 ? 9 : n; for (int i = 0; i < g_nfb; i++) { g_fb_im[i] = ims[i]; g_fb_lv[i] = levels[i]; } }
// a mip-chain pass whose sampler pins one level samples that level alone (nxnative's fb_pinned_level, nvn_mtl.m; "Upsample pass reading
// the level above the one it renders" in peanuts-docs/reference/rendering.md). The cut above assumes the pass downsamples. An upsample pass renders level n and reads level n + 1,
// chosen by its sampler's LOD clamp (n + 1..n + 1); in the view of the levels below n Vulkan clamps that read to level n - 1, a sharper level, and the chain adds it back up:
// Breath of the Wild's Sheikah glow came out blocky. GitHub issue #170
// The level a sampler lets a draw read, counted from the view's base, or -1: with a mip filter, a minimum and maximum LOD that are the same whole number pin every fetch to
// that level, whatever LOD the shader asks for (bias and anisotropy too: Vulkan clamps after them)
static int fb_samp_pin(const samp_par *p) {
    if (p->minf < NVN_MIN_FILTER_NEAREST_MIPMAP_NEAREST || p->lod_min != p->lod_max || !(p->lod_min >= 0.0f && p->lod_min <= 15.0f) || p->lod_min != (float)(int)p->lod_min) return -1;
    return (int)p->lod_min;
}
// The levels *l0, *nl (image levels) of a sampled view of a pass's own target, against its attached level att. pin: fb_samp_pin of the draw's sampler, or -1.
// A pinned level other than att (a view's last one when pin is past it, where the sampler's clamp ends): that level alone, on either side of att. Otherwise, a view
// starting below att: the levels below it. A view leaving att out, a single-level view and a view starting at att itself are left as they are (0); 1 = pinned, 2 = cut below
static int fb_view_levels(uint32_t *l0, uint32_t *nl, uint32_t att, int pin) {
    if (att < *l0 || att - *l0 >= *nl || *nl < 2) return 0;
    if (pin >= 0) { uint32_t lv = *l0 + ((uint32_t)pin < *nl ? (uint32_t)pin : *nl - 1); if (lv != att) { *l0 = lv; *nl = 1; return 1; } }
    if (att > *l0) { *nl = att - *l0; return 2; }
    return 0;
}
// The sampler a sampled view is read through (vka_tex_id_view_samp_rec; 0 = not known), on the recording thread
static _Thread_local int t_view_sid;
static int fb_pin_of(int sid) {
    if (sid <= 0) return -1;
    pthread_mutex_lock(&g_tmu); int pin = sid < g_nsreg ? fb_samp_pin(&g_sreg[sid]) : -1; pthread_mutex_unlock(&g_tmu);
    return pin;
}

// a sampled view that still holds an attached level of the open pass after the cuts below (a single-level view of that level, a view starting at it) is a real
// feedback loop, which the draw announces (vka_draw.c, VK_EXT_attachment_feedback_loop_dynamic_state) so that a tiling driver renders the pass in system memory.
// The aspects of such views since the last vka_tex_fb_loop_take, on the recording thread (views of a pass's own target are never memoized: view_of runs at each draw)
static _Thread_local uint32_t t_fb_loop;
uint32_t vka_tex_fb_loop_take(void) { uint32_t m = t_fb_loop; t_fb_loop = 0; return m; }
// a cube view's layer range as Vulkan counts it, faces (vka_cubeview.h cube_view_range: NVN counts a cube view's layers in cubes).
// v: the registration's view; tgt: its NVN target; shader_cube: the shader declares a cube or cube array. Returns 0 (unchanged), 1 (counted in cubes) or 2 (sampled as a cube)
// DM_VK_CUBE_VIEW_FIX=0 (diagnostic): the counts are taken as faces, as before (a cube view of one layer then has no cube view: it reads as unbound)
static int cube_view_layers(const view_t *v, const vka_img *im, int tgt, int shader_cube, uint32_t *a0, uint32_t *na) {
    if (!v) return 0;
    uint32_t b0 = *a0, bn = *na;
    int how = cube_view_range(v->set_layers, v->min_layer, v->nlayers, tgt == NVN_TEXTURE_TARGET_CUBEMAP || tgt == NVN_TEXTURE_TARGET_CUBEMAP_ARRAY, shader_cube,
                              (im->cflags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT) != 0, im->layers, &b0, &bn);
    if (!how || !VKA_ENV("DM_VK_CUBE_VIEW_FIX", 1)) return 0;
    *a0 = b0; *na = bn;
    static _Atomic int k; int c = atomic_fetch_add_explicit(&k, 1, memory_order_relaxed) + 1;
    if (c <= 4) VLOG("cube view fix: texture serial %llu (%ux%u, %u faces), NVN target %d, layers %u + %u%s: widened to its six faces (layers %u + %u)", (unsigned long long)im->serial, im->w, im->h,
                     im->layers, tgt, (unsigned)v->min_layer, (unsigned)v->nlayers, how == 1 ? " counted in cubes" : " sampled as a cube", b0, bn);
    else if (!(c & (c - 1))) VLOG("cube view fix: %d cube view requests widened to their faces so far", c);
    return how;
}

static VkImageView view_of(const treg_ent *e, vka_img *im, int vt_want, int storage, VkFormat ovr, int strict, VkFormat *actual) {
    vka_fmt f; const view_t *v = e->has_v ? &e->v : NULL;
    if (!vka_fmt_of(v && v->set_format ? v->format : e->t.d.format, &f)) f = im->f;
    uint32_t tl = im->base + im->levels - im->lvk, l0 = v && v->set_levels ? v->base_level : 0, nl = v && v->set_levels && v->nlevels ? v->nlevels : tl > l0 ? tl - l0 : 1;
    if (im->vtrack && !storage && l0 < im->vmin) { uint32_t cut = im->vmin - l0; nl = nl > cut ? nl - cut : 1; l0 = im->vmin; }   // a sparse texture: from its wholly mapped levels
    vksoft_view(im->base, &l0, &nl);   // texture levels → the image's (a sparse texture's left-out levels, a soft texture's level 0)
    l0 += im->lvk;   // (a level child: from its parent's level lvk)
    // a 3D image has no array layers of its own (im->layers is always 1, img_create): its registered view's layer range names a depth-slice range instead (NVN's
    // own 3D texture views, as a render target view's did already), bounded by its depth. Not forced to {0,1} here any more: a view whose target was overridden to 2D or
    // 2D_ARRAY (one or more slices, below) needs the real range; a true 3D (whole-volume) view still gets {0,1} once its type is known, where Vulkan requires it
    int img3d = im->d.target == NVN_TEXTURE_TARGET_3D;
    uint32_t dmax = img3d ? (im->depth ? im->depth : 1) : im->layers;
    uint32_t a0 = v && v->set_layers ? v->min_layer : 0, na = v && v->set_layers && v->nlayers ? v->nlayers : (a0 < dmax ? dmax - a0 : 1);
    cube_view_layers(v, im, v && v->set_target ? v->target : e->t.d.target, vt_want == VK_IMAGE_VIEW_TYPE_CUBE || vt_want == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY, &a0, &na);   // cubes → faces
    if (l0 >= im->levels || a0 >= dmax) return VK_NULL_HANDLE;
    if (l0 + nl > im->levels) nl = im->levels - l0;
    if (a0 + na > dmax) na = dmax - a0;
    // the pinned level alone, else the levels below (fb_view_levels; upstream cut to the levels below only)
    if (vt_want >= 0 && !storage) for (int i = 0, pin = -2; i < g_nfb; i++) if (g_fb_im[i] == im) {
        uint32_t ol0 = l0, onl = nl;
        if (pin == -2) pin = fb_pin_of(t_view_sid);   // (once a view, and only for a pass's own target)
        int how = fb_view_levels(&l0, &nl, g_fb_lv[i], pin);
        if (how == 1) { static _Atomic int n; if (!atomic_exchange(&n, 1)) VLOG("a pass samples the texture it renders (serial %llu level %u) through levels %u+%u, its sampler pinned to level %u: sampled through that level alone", (unsigned long long)im->serial, g_fb_lv[i], ol0, onl, l0); }
        if (how == 2) { static _Atomic int n; if (!atomic_exchange(&n, 1)) VLOG("a pass samples the texture it renders (serial %llu level %u) through levels %u+%u: sampled through the levels below it", (unsigned long long)im->serial, g_fb_lv[i], ol0, onl); }
        if (g_fb_lv[i] >= l0 && g_fb_lv[i] - l0 < nl) t_fb_loop |= im->f.kind >= 3 ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;   // a feedback loop (above)
    }

    int tgt = v && v->set_target ? v->target : e->t.d.target;
    VkComponentMapping m = {0};
    if (storage) nl = 1;
    else if (v && v->set_swizzle) m = (VkComponentMapping){swz1(v->swz[0]), swz1(v->swz[1]), swz1(v->swz[2]), swz1(v->swz[3])};
    else if (e->t.set_swz) m = (VkComponentMapping){swz1(e->t.swz & 7), swz1(e->t.swz >> 3 & 7), swz1(e->t.swz >> 6 & 7), swz1(e->t.swz >> 9 & 7)};
    else { int fmt = v && v->set_format ? v->format : e->t.d.format; if (fmt == 0x37 || fmt == 0x6D || fmt == 0x6E || fmt == 0x6F || fmt == 0x70 || (fmt >= 0x71 && fmt <= 0x78) || fmt == 0x99 || fmt == 0x9B) m.a = VK_COMPONENT_SWIZZLE_ONE; }
    VkImageViewType vt = vt_want >= 0 ? (VkImageViewType)vt_want : view_type(tgt, na);
    // What the image's type lets the view be (img_create: 3D for a 3D target, 1D for the 1D targets, cube-compatible for square 2D images of whole cubes).
    // a 3D image also takes a 2D or 2D-array view of one or more of its depth slices (img_create's VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT, Vulkan 1.1
    // maintenance1), which the mismatch below used to reject outright for every non-3D view of a 3D image ("texture ID N has no view of shape 0x1" for an 8x8x8 3D
    // texture viewed through a registration whose target was overridden to 2D for one Z slice: it read as unbound instead of that slice)
    if (vt == VK_IMAGE_VIEW_TYPE_1D || vt == VK_IMAGE_VIEW_TYPE_1D_ARRAY) return VK_NULL_HANDLE;   // no 1D images (img_create)
    if (img3d ? (vt != VK_IMAGE_VIEW_TYPE_3D && vt != VK_IMAGE_VIEW_TYPE_2D && vt != VK_IMAGE_VIEW_TYPE_2D_ARRAY) : vt == VK_IMAGE_VIEW_TYPE_3D) return VK_NULL_HANDLE;
    if (img3d && vt != VK_IMAGE_VIEW_TYPE_3D) nl = 1;   // a slice view of a 3D image is one level (Vulkan: levelCount 1 for a 2D/2D-array view of a 3D image)
    if (vt == VK_IMAGE_VIEW_TYPE_CUBE || vt == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY) {
        // (a cube view needs a cube-compatible image, img_create: not a sparse one, nor a 3D or 1D one)
        if (!(im->cflags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT) || im->w != im->h || im->layers < 6 || im->layers % 6 || im->samples > 1 || na < 6) return VK_NULL_HANDLE;
        if (vt == VK_IMAGE_VIEW_TYPE_CUBE) na = 6; else na -= na % 6;
    } else if (vt == VK_IMAGE_VIEW_TYPE_1D || vt == VK_IMAGE_VIEW_TYPE_2D) na = 1;
    else if (vt == VK_IMAGE_VIEW_TYPE_3D) { a0 = 0; na = 1; }
    VkImageAspectFlags asp = im->aspect == VK_IMAGE_ASPECT_COLOR_BIT ? VK_IMAGE_ASPECT_COLOR_BIT : e->t.stencil || (v && v->set_dsmode && v->dsmode) ? VK_IMAGE_ASPECT_STENCIL_BIT : im->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_STENCIL_BIT;
    return image_view(im, ovr ? ovr : e->img || storage ? f.vk : f.view, vt, asp, l0, nl, a0, na, storage ? NULL : &m, strict, actual);
}

// n (a new image of im's texture) takes im's place: im's content copied into it, its VkImage, memory, usage and format list swapped into im, so every serial and view
// that shares im follows; the old VkImage goes once the submissions that may use it complete (or with the last hold). Caller holds g_tmu; no render pass open in cb.
// Returns how many texture IDs were rewritten (img_storage_upgrade, img_relist)
static int img_swap_in(vka_img *im, vka_img *n, VkCommandBuffer cb) {
    vka_img_barrier(cb, n->img, im->aspect, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    VkImageCopy c[16]; uint32_t nc = 0;
    for (uint32_t lv = 0; lv < im->levels && nc < 16; lv++) {
        VkImageSubresourceLayers sr = {im->aspect, lv, 0, im->layers};
        c[nc++] = (VkImageCopy){sr, {0, 0, 0}, sr, {0, 0, 0}, {im->w >> lv ? im->w >> lv : 1, im->h >> lv ? im->h >> lv : 1, im->depth >> lv ? im->depth >> lv : 1}};
    }
    vk.vkCmdCopyImage(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, n->img, VK_IMAGE_LAYOUT_GENERAL, nc, c);
    vka_barrier(cb);
    VkImage oi = im->img; vka_imem od = im->m; void *ov = im->views; uint64_t ob = im->bytes;
    im->img = n->img; im->m = n->m; im->views = NULL; im->usage = n->usage; im->cflags = n->cflags; im->nvf = n->nvf; memcpy(im->vf, n->vf, sizeof im->vf); im->bytes = n->bytes; im->fl = n->fl;   // (the new image's list whole: its learned formats too, need among them)
    n->img = oi; n->m = od; n->views = ov; n->bytes = ob; g_img_bytes -= ob;
    if (im->holds) { n->zold = im->zold; im->zold = n; }
    else vka_after(vka_fence_last() + 1, img_destroy, n);
    // Views made of the old image are gone with it: the recording memo (g_tgen) and the registered pool slots that name the image are made again
    atomic_fetch_add_explicit(&g_tgen, 1, memory_order_release);
    int named = (int)redirty_ids(im);
    return named;
}
// DM_VK_IMG_UPGRADE=0: no image intent from a binding: made and kept without storage use, the binding reads as unbound (as before); live
// need: the view format the binding asks for (UNDEFINED: the image's own); storage use through it counts (img_create: EXTENDED_USAGE)
static int storage_able(const vka_img *im, VkFormat need) {
    return !im->no_storage && !im->rs && VKA_ENV("DM_VK_IMG_UPGRADE", 1) && im->aspect == VK_IMAGE_ASPECT_COLOR_BIT &&
           ((feats(im->f.vk) & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) || (need && (feats(need) & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)));
}
// A texture made without NVN's IMAGE flag and then bound to a shader image slot (nvn_mtl.m image_prepare: the binding is the image intent; some engines register a texture with
// RegisterTexture and use its handle in an image slot). Its image was made without storage use (img_create), so the shader's writes went nowhere and what read the texture
// afterwards saw what was there before: DKB's opening area drew purple (a compute pass writing a 1536x864 R11G11B10 target). The image is remade with storage use, its content
// copied, and swapped in place, so every serial and view that shares it follows; the old image goes once the submissions that may use it complete. Not while a thread outside
// recording holds it (the present reads img unlocked): that binding stays unbound and the next one tries again. Caller holds g_tmu; no render pass open in cb
// need: a view format the binding asks for (a texture view in another format of the same texel size, bound as a shader image): an image whose format list lacks it is remade
// the same way, once the pair is learned (img_view_learn), so the view sees the image's bits in that format instead of reading as unbound
static _Thread_local int t_decl_remake;   // set by vka_tex_id_view_decl_remake (img_storage_upgrade)
static int img_storage_upgrade(vka_img *im, VkCommandBuffer cb, VkFormat need) {
    int listed = !need || img_lists(im, need);
    if ((im->usage & VK_IMAGE_USAGE_STORAGE_BIT) && listed) return 1;
    if (im->par || im->nkids) { VRED_ONCE("texture serial %llu: a level child or its parent bound as a shader image needs remaking with storage use, which they do not take (vka_tex.c level_child): the binding reads as unbound", (unsigned long long)im->serial); return 0; }
    // a scaled render target bound as a shader image: the shader writes it in the texture's pixels, so it is made 1x first (vka_resscale.inc; its caller, id_view, holds
    // it once). Not inside an open pass (vka_tex_id_storage_pending ends it for a scaled image), and when it cannot be done now the binding reads as unbound this once
    if (im->rsc && (!cb || (cb == vka_rp_cb() && vka_rp_is_open()) || rs_set_locked(im, cb, 0, RS_WHY_STORAGE, 1) <= 0)) { vka_rs_st.skip++; return 0; }
    // - im->rb_holds: a texture readback's hold (vka_readback.inc) took the VkImage handle under the table lock and reads nothing of im unlocked, so it does
    // not stand in the way: the swap below keeps the old VkImage alive while any hold stands (zold), which is all the readback's recorded copy needs. Before, a
    // compute pass's first storage binding of an image a companion was reading was dropped for that pass
    // t_decl_remake: the declared-format remake (vka_tex_id_view_decl_remake) also takes an image the present holds (the window targets, held by their frame slot
    // until it is reused): the swap keeps the old VkImage and its views while any hold stands (zold), which is what the present's recorded blit needs
    if (!cb || !storage_able(im, need) || im->holds - (int)im->rb_holds > 1 + t_decl_remake) return 0;
    tex_t t = {0}; t.serial = im->serial; t.mem = im->mem; t.d = im->d; t.d.flags |= NVN_TEXTURE_FLAGS_IMAGE; t.L = im->L;
    vka_img *n = img_create(&t, &im->f, im->base);
    if (!n) return 0;
    if (need && !img_lists(n, need)) {   // the pair is not in the table (full, or DM_VK_VIEW_LEARN=0): the image stays as it is
        g_img_bytes -= n->bytes; img_destroy(n); return 0; }
    if (!(n->usage & VK_IMAGE_USAGE_STORAGE_BIT)) {   // the format's image limits refuse storage at this shape
        VRED("texture serial %llu %ux%u VkFormat %d: bound as a shader image, but the driver has no storage use for it at this shape: its writes go nowhere", (unsigned long long)im->serial, im->w, im->h, im->f.vk);
        g_img_bytes -= n->bytes; img_destroy(n); im->no_storage = 1; return 0; }
    int named = img_swap_in(im, n, cb);
    static _Atomic int k; if (atomic_fetch_add(&k, 1) < 16)
        VLOG("texture serial %llu %ux%u format %#x (VkFormat %d) flags %#x: bound as a shader image %s, remade with storage use%s (content copied, %d texture IDs rewritten)",
             (unsigned long long)im->serial, im->w, im->h, im->d.format, im->f.vk, im->d.flags, listed ? "without the image flag" : "through a view in another format", listed ? "" : " and that format in its list", named);
    return 2;
}

// A shader-image binding's view format need, when it is another uncompressed format of im's texel size that im's format list lacks: the pair is learned for every size of
// image-intent textures (vl_formats), and need is returned for the caller to remake im with it (img_storage_upgrade). UNDEFINED: none needed, or the pair cannot be listed
static VkFormat img_view_learn_fmt(VkFormat need, vka_img *im) {
    if (!need || need == im->f.vk || im->f.kind > 2 || compressed(&im->f)) return VK_FORMAT_UNDEFINED;
    pthread_mutex_lock(&g_tmu); int listed = img_lists(im, need); pthread_mutex_unlock(&g_tmu);
    if (listed) return VK_FORMAT_UNDEFINED;
    pthread_mutex_lock(&g_vlmu);
    int ok = vl_pair_ok(im->f.vk, need);
    if (ok && vl_learn(im->f.vk, need, 0, 0))
        VLOG("image VkFormat %d (NVN %#x, %ux%u) bound as a shader image through a view as VkFormat %d: learned for image-intent textures of that format at every size", im->f.vk, im->d.format, im->w, im->h, need);
    pthread_mutex_unlock(&g_vlmu);
    return ok ? need : VK_FORMAT_UNDEFINED;
}
static vka_fmt view_fmt(const treg_ent *e, const vka_img *im) {   // the format texture e is viewed in: its texture view's, else its own
    vka_fmt f; const view_t *v = e->has_v ? &e->v : NULL;
    if (!vka_fmt_of(v && v->set_format ? v->format : e->t.d.format, &f)) f = im->f;
    return f;
}
static VkFormat img_view_learn(const treg_ent *e, vka_img *im) { return img_view_learn_fmt(view_fmt(e, im).vk, im); }
// A sampled view in another format of im's texel size that im's list lacks (the class twin a shader's sampled type asks for: Luigi's Mansion 3 samples a 28x33x14
// R32G32_UINT 3D texture as float, R32G32_SFLOAT). The pair was learned at the first such view (image_view) for the images made from then on, but an image made before it
// kept its list, and the strict view read as unbound for the life of that image ("has no view of shape ..."): with dynamic resolution, images of a new size are made
// before their pair is learned at every change. The image is now remade with the format in its list, its content copied (img_swap_in, as img_storage_upgrade does for a
// shader image), outside a pass: one asked inside a pass is pending (vka_relist.h) and the next draw's preparation ends the pass for it (vka_tex_id_pending).
// DM_VK_VIEW_RELIST=0: unbound as before. Live. Under g_tmu
static int relist_on(void) { return VKA_ENV("DM_VK_VIEW_RELIST", 1) && VKA_ENV("DM_VK_VIEW_LEARN", 1) && VKA_ENV("DM_VK_UBWC", 1); }
static int in_fb(const vka_img *im);
// The image can be remade in place: not a level child or parent, not scaled, sparse, zero-shared, video or a GL texture's; not bound to an image family's allocation (the
// remade image would get memory of its own and leave the family, whose other sizes keep aliasing the allocation: vka_imgfam.h); not a target of the open pass (in_fb)
static int relist_able(const vka_img *im) {
    return im->img && !im->m.fam && !in_fb(im) && !im->par && !im->nkids && !im->rsc && !im->rs && !im->vpool && !im->vbind && !im->m.z && !im->is_video && !im->gl_ahb && im->f.kind <= 2 && !compressed(&im->f);
}
// The pair (im's format, v) learned for im's size, and an image remade now takes v in its list (img_create's vl_formats). Caller holds g_tmu
static int relist_takes(const vka_img *im, VkFormat v) {
    pthread_mutex_lock(&g_vlmu);
    int ok = vl_pair_ok(im->f.vk, v);
    if (ok) {
        if (vl_learn(im->f.vk, v, im->w, im->h))
            VLOG("image VkFormat %d (NVN %#x, %ux%u) asked for a sampled view as VkFormat %d, which its format list does not have: learned (images of this format and size made from now on, and in the next runs, take it); this image is remade with it", im->f.vk, im->d.format, im->w, im->h, v);
        VkFormat x[VKFL_MAX]; int n = vl_formats(im->f.vk, im->w, im->h, (im->d.flags & NVN_TEXTURE_FLAGS_IMAGE) || (im->usage & VK_IMAGE_USAGE_STORAGE_BIT), x, VL_PER_IMAGE); ok = 0;
        for (int k = 0; k < n; k++) ok |= x[k] == v;
    }
    pthread_mutex_unlock(&g_vlmu);
    return ok;
}
static int relist_cb_ok(VkCommandBuffer cb) { return cb && !(cb == vka_rp_cb() && vka_rp_is_open()); }
// Remakes im with v in its list (content copied). 1 = remade; 0 = not (put_off: possible later, the image held or a pass open). Caller holds g_tmu; im held once by the caller
static int img_relist(vka_img *im, VkCommandBuffer cb, VkFormat v, int *put_off) {
    *put_off = 0;
    if (img_lists(im, v)) return 1;
    if (im->img && in_fb(im)) { *put_off = 1; return 0; }   // (a target of the open pass: after it)
    if (!relist_able(im)) return 0;
    if (!relist_cb_ok(cb) || im->holds - (int)im->rb_holds > 1) { *put_off = 1; return 0; }
    tex_t t = {0}; t.serial = im->serial; t.mem = im->mem; t.d = im->d; t.L = im->L;
    if (im->usage & VK_IMAGE_USAGE_STORAGE_BIT) t.d.flags |= NVN_TEXTURE_FLAGS_IMAGE;   // (storage use it was given, img_storage_upgrade, stays)
    vka_img *n = img_create(&t, &im->f, im->base);
    if (!n) { *put_off = 1; return 0; }
    if (!img_lists(n, v) || n->samples != im->samples || n->levels != im->levels || n->layers != im->layers || n->depth != im->depth || n->w != im->w || n->h != im->h ||
        ((im->usage & ~n->usage) & (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT))) {
        g_img_bytes -= n->bytes; img_destroy(n); return 0; }
    vka_barrier(cb);   // (what drew or wrote im before is done before the copy reads it)
    int named = img_swap_in(im, n, cb);
    static _Atomic int k; if (atomic_fetch_add(&k, 1) < 16)
        VLOG("texture serial %llu %ux%ux%u format %#x (VkFormat %d): sampled through a view as VkFormat %d, remade with that format in its list (content copied, %d texture IDs rewritten)",
             (unsigned long long)im->serial, im->w, im->h, im->depth, im->d.format, im->f.vk, v, named);
    return 1;
}
// id_view's step for a sampled view in format v (UNDEFINED: none asked) of im: a remake pending for im made now when cb is outside a pass, whichever binding of im brought
// it here; then v: remade now when possible, else noted pending. One try per image and format. Caller holds g_tmu
static void relist_step(vka_img *im, VkCommandBuffer cb, VkFormat v) {
    if (!relist_on()) return;
    uint64_t now = vka_frame(); int changed = 0;
    if (g_rl.npend) { vkrl_age(&g_rl, now); changed = 1; }
    uint32_t pend = g_rl.npend ? vkrl_pending(&g_rl, im, im->serial) : 0;
    if (pend && relist_cb_ok(cb)) {
        int off = 0, ok = img_relist(im, cb, (VkFormat)pend, &off);
        vkrl_tried(&g_rl, im, im->serial, pend, !ok && off, now);
    }
    if (v && !img_lists(im, v) && !vkrl_find(&g_rl, im, im->serial, (uint32_t)v) &&   // (tried for this image and format already: not again)
        vkrl_view_plan(&im->fl, im->f.vk, v, vl_pair_ok(im->f.vk, v), relist_able(im), relist_takes(im, v)) == VKRL_RELIST) {
        int off = 1;
        if (!(relist_cb_ok(cb) && img_relist(im, cb, v, &off)) && vkrl_note(&g_rl, im, im->serial, (uint32_t)v, now)) {
            changed = 1;
            if (off) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VLOG("texture serial %llu: a sampled view as VkFormat %d asked inside a pass: the image is remade with it before the next draw that binds it", (unsigned long long)im->serial, v); }
            else vkrl_tried(&g_rl, im, im->serial, (uint32_t)v, 0, now);   // (refused for good: the binding reads as before, and the image is not tried again with v)
        }
    }
    if (changed) atomic_store_explicit(&g_rl_npend, g_rl.npend, memory_order_relaxed);
}
// The image of a view the recording memo would keep waits to be remade (vka_tex_id_view_rec: not memoized then, so vka_tex_id_pending_rec still sees the remake)
static int relist_im_pending(const vka_img *im) {
    if (!im || !atomic_load_explicit(&g_rl_npend, memory_order_relaxed)) return 0;
    pthread_mutex_lock(&g_tmu); int r = vkrl_pending(&g_rl, im, im->serial) != 0; pthread_mutex_unlock(&g_tmu);
    return r;
}
// A remake pending for the image of texture ID id (vka_tex_id_pending: the draw ends its pass first). Caller holds g_tmu
static int relist_pending_locked(int id) {
    if (!atomic_load_explicit(&g_rl_npend, memory_order_relaxed) || !relist_on()) return 0;
    const treg_ent *te = treg_lookup(id);
    smap_ent *e = id > 0 && te->t.serial ? map_get(te->t.serial) : NULL;
    return e && e->im && vkrl_pending(&g_rl, e->im, e->im->serial) != 0;
}

// A finalized pool's storage may be unmapped. A registration also remains usable if the
// game initializes the same pool object again with the same storage at the same offset.
// pgen 0: storage_mode handles a pool that was not live when registered. The caller holds
// nvn_pool_use from this check until the image is made and uploaded.
int treg_dead(int id, const treg_ent *e) {
    int dead = e->t.pool && e->pgen && !nvn_pool_registration_live(&e->t, e->pgen);
    if (dead) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VLOG("texture ID %d (serial %llu, storage %p): its pool %p was finalized after the registration: null view", id, (unsigned long long)e->t.serial, (void *)e->t.mem, (const void *)e->t.pool); }
    return dead;
}
void write_tex(int id, VkCommandBuffer cb, VkWriteDescriptorSet *w, VkDescriptorImageInfo *ii, uint64_t *serial) {   // caller holds g_tmu; it is let go while the image is made. serial: the image's (0: the null view)
    treg_ent ent = *treg_lookup(id), *e = &ent;
    if (e->img && VKA_ENV("DM_VK_IMG_UPGRADE", 1)) e->t.d.flags |= NVN_TEXTURE_FLAGS_IMAGE;   // an image registration is image intent (nvn_mtl.m image_prepare), with or without the texture's IMAGE flag
    // DM_VK_EAGER_TEX=1: the slot's image is made here (and uploaded) when it is not made yet. A texture a shader reads only through the pool (a bindless handle from a
    // record in a storage buffer, as agl / gsys lit materials read their lightmaps) has no other first use, and a slot written while its image is not made stays the null
    // view (reads 0) until something rewrites it (Ocarina of Time's lightmaps: black walls in Link's house). Default 0, only an image already made is named: making one for
    // every registered texture made an image of every texture the game holds in its pools, kept while the pool lives (vka_tex_prune_locked), on top of the pools themselves:
    // Ocarina of Time 6,000 images and 3.1-3.6 GiB of them in Link's house instead of 1,400 and 1.6 GiB, up to 4.5 GiB on a roam, and Android's low-memory killer closed it
    // (peanuts-docs/reference/rendering.md "Textures read only through the pool were never made", issue #97). Open: make such a texture at its first read through the pool
    // A slot the GPU read through the pool while it held the null view (PFB_WANT, "Texture pool reads") is made here as a first use: the image the read asked for
    int want = g_pfb_st && (g_pfb_st[id] & PFB_WANT), eager = want || VKA_ENV("DM_VK_EAGER_TEX", 0);
    if (want) g_pfb_st[id] &= (uint8_t)~PFB_WANT;
    vka_img *im = NULL;
    if (eager) {
        pthread_mutex_unlock(&g_tmu);
        nvn_pool_use(1);
        g_first_sampled = !e->img;   // (a texture ID in the sampled table: a first use here is a sample, storage_sampled_content)   //
        im = treg_dead(id, e) ? NULL : vka_tex_get(&e->t, cb);
        g_first_sampled = 0;
        nvn_pool_use(0);
        if (im) { pthread_mutex_lock(&g_tmu); im->holds++; pthread_mutex_unlock(&g_tmu); }
    } else {
        smap_ent *se = e->t.serial ? map_get(e->t.serial) : NULL;
        im = se ? se->im : NULL;
        if (im) im->holds++;
        pthread_mutex_unlock(&g_tmu);
    }
    // (img_storage_upgrade runs without nvn_pool_use: it copies image to image and never reads the storage)
    if (im && e->img && im->m.z) { pthread_mutex_lock(&g_tmu); img_own(im, cb); pthread_mutex_unlock(&g_tmu); }   // (shaders write it: memory of its own first)
    if (im && e->img && !(im->usage & VK_IMAGE_USAGE_STORAGE_BIT)) { pthread_mutex_lock(&g_tmu); img_storage_upgrade(im, cb, VK_FORMAT_UNDEFINED); pthread_mutex_unlock(&g_tmu); }
    if (im && e->img) { VkFormat need = img_view_learn(e, im); if (need) { pthread_mutex_lock(&g_tmu); img_storage_upgrade(im, cb, need); pthread_mutex_unlock(&g_tmu); } }
    VkImageView view = (im && !treg_dead(id, e)) ? view_of(e, im, -1, 0, VK_FORMAT_UNDEFINED, 0, NULL) : VK_NULL_HANDLE;
    if (!view) view = g_null_view;
    *serial = view != g_null_view && im ? im->serial : 0;
    pthread_mutex_lock(&g_tmu);
    if (g_pfb_st && !e->img) {   // (whether the slot holds the null view: a pool read of it asks for its image, pfb_hit)
        if (view == g_null_view) g_pfb_st[id] |= PFB_NULL; else g_pfb_st[id] &= (uint8_t)~PFB_NULL;
        if (want && im) { g_pfb_made++; g_pfb_made_b += im->bytes; if (g_pfb_st[id] & PFB_MADE) g_pfb_again++; g_pfb_st[id] |= PFB_MADE; }   // (again: an ID whose image a read made before, evicted since)
    }
    im_unhold_locked(im);
    // t_no_wr_stamp: the slot is written whenever it is made or dirtied again (redirty_ids after an eviction), not when a shader writes the image, so it counts no redraw
    if (im && e->img) { pthread_mutex_unlock(&g_tmu); t_no_wr_stamp = 1; vka_img_written(im); t_no_wr_stamp = 0; pthread_mutex_lock(&g_tmu); }   // an image registration: shaders write it (vka_tex_id_view)
    *ii = (VkDescriptorImageInfo){VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL};
    *w = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_set, .dstBinding = e->img ? 2 : 0, .dstArrayElement = (uint32_t)id, .descriptorCount = 1,
                                .descriptorType = e->img ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = ii};
}

// ---------- What each slot of the pool tables holds ----------
// The pool tables (set 1: the sampled table, binding 0, and the image table, binding 2) are one update-after-bind set that every command buffer in flight reads.
// UPDATE_UNUSED_WHILE_PENDING lets a slot be written while command buffers are pending only when none of them uses it; a shader that reads texture ID i through the pool
// (a bindless handle from memory: GPU-driven materials) uses slot i, and the host cannot know which IDs a pending part reads. Until 2026-11-10 every direct binding of a
// texture (id_view, at each draw or dispatch that named it) wrote its slot with the view in that binding's shape and class: a compute pass that binds a texture as a
// storage image in another format, or a shader that samples it as another type, wrote another view into the slot than a draw before it, and back again at the next
// binding of the first kind, while the parts recorded before were already on the GPU reading that slot. With GPU waits on, Mario Kart World 1.8.0's frames alternate
// between queue 1's render parts and queue 6's compute parts up to six times, each handed to the queue as soon as it is recorded (the GPU idles, so it runs each part
// while the next one, of the other queue, is recorded and rewrites the slots the running one reads). Now a slot holds one view: the texture's own (its registration's
// type, format and range: what write_tex writes at a submission's start), written only when it changes (a first image, an image made again); a binding's own view goes
// only into that draw's descriptors. g_sv: the view each slot was last written with and its image's serial (under g_tmu; a view handle may be reused once its image is
// gone, a serial never is). DM_VK_POOL_SLOT_BIND=1 (live) writes the binding's view as before
static vkps g_sv[3];   // bindings 0 (sampled) and 2 (images) (vka_poolslot.h)
static uint64_t g_slot_bindw;   // slots written with a binding's own view (DM_VK_POOL_SLOT_BIND=1)
void vka_tex_slot_counts(uint64_t *writes, uint64_t *changes) { pthread_mutex_lock(&g_tmu); *writes = g_sv[0].writes + g_sv[2].writes; *changes = g_sv[0].changes + g_sv[2].changes; pthread_mutex_unlock(&g_tmu); }
// Slot id of binding b will hold v: 1 = write it (another view than it holds, or not known yet), 0 = it holds v already. why: 1 a binding, 2 a submission's start
int slot_put_locked(int b, int id, VkImageView v, uint64_t serial, int why) {
    if (b < 0 || b > 2 || id <= 0 || !v) return v != VK_NULL_HANDLE;
    const void *old = NULL;
    if (!vkps_put(&g_sv[b], (uint32_t)id, (const void *)v, serial, &old)) return 0;
    if (old) vka_qtrace(QT_SLOT, (uint64_t)why, 0, (uint64_t)(uintptr_t)old, (uint32_t)b, (uint32_t)id, 0, 0, (const volatile void *)v);
    return 1;
}
// ---------- Per-draw lookups (vka_draw.c) ----------
// A shader's binding names the shape it samples (dim: SPIR-V Dim, array, multisample, sampled type): the view is made in that shape when the image allows it, else none
static int dim_view_type(uint8_t dim) {
    int a = (dim & DMSH_VK_DIM_ARRAY) != 0;
    switch (dim & DMSH_VK_DIM_MASK) {
    case 0: return a ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D;
    case 1: return a ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    case 2: return VK_IMAGE_VIEW_TYPE_3D;
    case 3: return a ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE;
    default: return -1;
    }
}
static VkImageView id_view(int id, VkCommandBuffer cb, uint8_t dim, int storage, vka_img **imo, VkFormat force, VkFormat *actual, vksm_stamp *stamp);
VkImageView vka_tex_id_view(int id, VkCommandBuffer cb, uint8_t dim, int storage, VkImageLayout *layout) {
    if (layout) *layout = VK_IMAGE_LAYOUT_GENERAL;
    return id_view(id, cb, dim, storage, NULL, VK_FORMAT_UNDEFINED, NULL, NULL);
}
static int in_fb(const vka_img *im) { for (int i = 0; i < g_nfb; i++) if (g_fb_im[i] == im) return 1; return 0; }   // (a view of a pass's own target is cut to its other levels: view_of)
// Texture ID id stands for an image the open pass draws into (any level): 1 = colour attachment, 2 = depth / stencil attachment, 0 = neither. A draw sampling it after a
// game barrier inside the pass (or sampling depth after SetRenderTargets continued the pass) needs the pass ended first (vka_draw.c). An ID whose image is not made yet is
// not one (the pass's attachments were made when it opened; make_images ends the pass for a new one anyway)
int vka_tex_id_in_pass(int id) {
    if (!g_nfb || id <= 0) return 0;
    pthread_mutex_lock(&g_tmu);
    int r = 0;
    const treg_ent *te = treg_lookup(id);
    if (te->t.serial) { smap_ent *e = map_get(te->t.serial); if (e && e->im && in_fb(e->im)) r = e->im->f.kind >= 3 ? 2 : 1; }
    pthread_mutex_unlock(&g_tmu);
    return r;
}
typedef struct { int id; uint8_t dim; uint32_t ver, gen; vka_img *im; VkImageView v; VkFormat fmt; vksm_stamp stamp; } vmemo;   // keep the view's resolved format with its handle
static vmemo g_vm[8192];
static inline vmemo *vm_slot(int id, uint8_t dim) { return &g_vm[(((unsigned)id * 2654435761u) ^ ((unsigned)dim * 40503u)) & 8191]; }
static inline int vm_hit(const vmemo *m, int id, uint8_t dim) {
    return m->id == id && m->dim == dim && g_tver && m->ver == atomic_load_explicit(&g_tver[id], memory_order_acquire) && m->gen == atomic_load_explicit(&g_tgen, memory_order_acquire) && vksm_stamp_valid(g_tmap_gen, m->stamp) && !in_fb(m->im);
}
int vka_tex_id_in_pass_rec(int id, uint8_t dim) {
    if (!g_nfb || id <= 0) return 0;
    if (id < (1 << 20) && VKA_ENV("DM_VK_TEX_MEMO", 1)) {
        const vmemo *m = vm_slot(id, dim);
        if (m->id == id && m->dim == dim && g_tver && m->ver == atomic_load_explicit(&g_tver[id], memory_order_acquire) && m->gen == atomic_load_explicit(&g_tgen, memory_order_acquire) && vksm_stamp_valid(g_tmap_gen, m->stamp) && m->im)
            return in_fb(m->im) ? (m->im->f.kind >= 3 ? 2 : 1) : 0;
    }
    return vka_tex_id_in_pass(id);
}
// vka_tex_id_view for the recording thread (one thread at a time: the replay worker, or the submitting thread inline), with the memo; storage images take the full path
VkImageView vka_tex_id_view_rec(int id, VkCommandBuffer cb, uint8_t dim, int storage, VkFormat *actual) {   // these views are always in GENERAL
    if (storage || id <= 0 || id >= (1 << 20) || !VKA_ENV("DM_VK_TEX_MEMO", 1)) return id_view(id, cb, dim, storage, NULL, VK_FORMAT_UNDEFINED, actual, NULL);
    vmemo *m = vm_slot(id, dim);
    if (vm_hit(m, id, dim)) {
        if (m->im) { m->im->last_frame = vka_frame(); m->im->last_fence = vka_fence_last(); }
        if (actual) *actual = m->fmt;
        return m->v;
    }
    uint32_t gen = atomic_load_explicit(&g_tgen, memory_order_acquire), ver = g_tver ? atomic_load_explicit(&g_tver[id], memory_order_acquire) : 0;
    vksm_stamp stamp = {0}; VkFormat fmt = VK_FORMAT_UNDEFINED; vka_img *im = NULL; VkImageView v = id_view(id, cb, dim, 0, &im, VK_FORMAT_UNDEFINED, &fmt, &stamp);
    if (im) { im->last_frame = vka_frame(); im->last_fence = vka_fence_last(); }
    if (v && im && g_tver && !in_fb(im) && !relist_im_pending(im)) *m = (vmemo){id, dim, ver, gen, im, v, fmt, stamp};   // (not while its image waits to be remade: relist_im_pending)
    if (actual) *actual = fmt;
    return v;
}
// the same read through sampler ID sid (0: not known), whose pinned level a view of the open pass's own target follows (fb_view_levels).
// Such a view is never memoized (above), so the memo needs no sampler
VkImageView vka_tex_id_view_samp_rec(int id, int sid, VkCommandBuffer cb, uint8_t dim, int storage, VkFormat *actual) {   // actual (vka_tex_id_view_rec)
    t_view_sid = sid; VkImageView v = vka_tex_id_view_rec(id, cb, dim, storage, actual); t_view_sid = 0;
    return v;
}
int vka_tex_id_pending_rec(int id, uint8_t dim) {   // 0 at once when the memo holds the ID (its image was made)
    if (id > 0 && id < (1 << 20) && VKA_ENV("DM_VK_TEX_MEMO", 1) && vm_hit(vm_slot(id, dim), id, dim)) return 0;
    return vka_tex_id_pending(id);
}
// per-submission premake memo for DM_VK_TABLE_PREMAKE (vka_draw.c make_images). Once (id, dim) has been confirmed non-pending, slotted, and stamped
// last_frame/last_fence in submission sub, subsequent draws in the same submission skip vka_tex_id_pending_rec / vka_tex_id_view_rec while its registration and image epochs hold
typedef struct { uint64_t sub; int id; uint8_t dim; uint32_t ver, gen; vksm_stamp stamp; } pmemo;
static pmemo g_pm[4096];
int vka_tex_id_premake_rec(int id, VkCommandBuffer cb, uint8_t dim, int dry, uint64_t sub) {
    if (id <= 0 || id >= (1 << 20) || !g_tver || !VKA_ENV("DM_VK_TEX_MEMO", 1)) {
        if (vka_tex_id_pending_rec(id, dim)) { if (dry) return 1; vka_tex_id_view(id, cb, dim, 0, NULL); return 1; }
        if (dry) vka_tex_id_view_rec(id, cb, dim, 0, NULL);
        return 0;
    }
    uint32_t gen = atomic_load_explicit(&g_tgen, memory_order_acquire), ver = atomic_load_explicit(&g_tver[id], memory_order_acquire);
    pmemo *p = &g_pm[((unsigned)id * 7u + dim) & 4095];
    if (p->sub == sub && p->id == id && p->dim == dim && p->ver == ver && p->gen == gen && vksm_stamp_valid(g_tmap_gen, p->stamp)) return 0;
    vmemo *m = vm_slot(id, dim);
    if (vm_hit(m, id, dim)) {
        if (m->im) { m->im->last_frame = vka_frame(); m->im->last_fence = vka_fence_last(); }
        *p = (pmemo){sub, id, dim, ver, gen, m->stamp};
        return 0;
    }
    if (vka_tex_id_pending(id)) {
        if (dry) return 1;
        vka_tex_id_view_rec(id, cb, dim, 0, NULL);
        if (vm_hit(m, id, dim)) *p = (pmemo){sub, id, dim, ver, gen, m->stamp};
        return 1;
    }
    if (dry) {
        vka_tex_id_view_rec(id, cb, dim, 0, NULL);
        if (vm_hit(m, id, dim)) *p = (pmemo){sub, id, dim, ver, gen, m->stamp};
    }
    return 0;
}
// The Vulkan format texture ID id is viewed in (its texture view's, else its own), UNDEFINED for none. Not its image's: textures of one memory and shape share an image made in
// the first one's format, so an image's own format can be another texture's (Ocarina of Time's RGB9E5 upscaler input lives in a B10G11R11 image; vka_draw.c NDSR)
VkFormat vka_tex_id_vkfmt(int id) {
    pthread_mutex_lock(&g_tmu);
    VkFormat r = VK_FORMAT_UNDEFINED;
    const treg_ent *e = treg_lookup(id);
    if (id > 0 && e->t.serial) {
        vka_fmt f;
        if (vka_fmt_of(e->has_v && e->v.set_format ? e->v.format : e->t.d.format, &f)) r = f.vk;
    }
    pthread_mutex_unlock(&g_tmu);
    return r;
}
// The bytes of texture ID id's texel in the format it is viewed in (vka_tex_id_vkfmt, into *vk), 0 for a block-compressed format or none: img_retype (vka_draw.c) takes them to
// tell a raw access the size of the texel from another (vka_imgdecl.h vkid_float_rule)
int vka_tex_id_texel(int id, VkFormat *vk) {
    pthread_mutex_lock(&g_tmu);
    int n = 0; *vk = VK_FORMAT_UNDEFINED;
    const treg_ent *e = treg_lookup(id);
    if (id > 0 && e->t.serial) {
        vka_fmt f;
        if (vka_fmt_of(e->has_v && e->v.set_format ? e->v.format : e->t.d.format, &f)) { *vk = f.vk; n = f.bw == 1 && f.bh == 1 ? f.bpb : 0; }
    }
    pthread_mutex_unlock(&g_tmu);
    return n;
}
// a buffer texture as a texel buffer (a shader's UNIFORM_TEXEL_BUFFER or STORAGE_TEXEL_BUFFER binding, vka_draw.c tbuf_view): where its elements are in guest memory, the
// bytes they take and the format they are read in. want: the numeric class the shader declares (0 float, 1 uint, 2 sint; a texture of another class of the same texel size is read
// through its class twin, as a texture's view is). 0 when the ID is no buffer texture (a 1D or 2D texture there reads as unbound), the format has no texel buffer use, or it is not
// whole texels of guest memory
static VkFormatFeatureFlags buf_feats(VkFormat f) {   // texel buffer use of a format (cached)
    static struct { VkFormat f; VkFormatFeatureFlags ff; } cache[64]; static int n; static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mu);
    for (int i = 0; i < n; i++) if (cache[i].f == f) { VkFormatFeatureFlags ff = cache[i].ff; pthread_mutex_unlock(&mu); return ff; }
    VkFormatProperties p; vk.vkGetPhysicalDeviceFormatProperties(V.pd, f, &p);
    if (n < 64) cache[n++].f = f, cache[n - 1].ff = p.bufferFeatures;
    pthread_mutex_unlock(&mu);
    return p.bufferFeatures;
}
int vka_tex_id_tbuf(int id, int want, int storage, uint64_t *addr, uint64_t *bytes, VkFormat *fmt, uint32_t *texel) {
    int ok = 0;
    pthread_mutex_lock(&g_tmu);
    const treg_ent *e = treg_lookup(id);
    if (id > 0 && e->t.serial && e->t.d.target == NVN_TEXTURE_TARGET_BUFFER && e->t.mem) {
        vka_fmt f;
        if (vka_fmt_of(e->has_v && e->v.set_format ? e->v.format : e->t.d.format, &f) && f.bw == 1 && f.bh == 1 && f.kind < 3 && f.bpb) {
            int have = f.kind == 1 ? 1 : f.kind == 2 ? 2 : 0; VkFormat vf = f.vk;
            if (want != have) vf = class_twin(f.vk, want);
            uint64_t n = (uint64_t)e->t.d.width * f.bpb; if (e->t.L.size && n > e->t.L.size) n = e->t.L.size / f.bpb * f.bpb;
            if (vf != VK_FORMAT_UNDEFINED && n && (buf_feats(vf) & (storage ? VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT : VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT))) {
                *addr = (uint64_t)(uintptr_t)e->t.mem; *bytes = n; *fmt = vf; *texel = f.bpb; ok = 1; }
        }
    }
    pthread_mutex_unlock(&g_tmu);
    return ok;
}
// recording-thread memo for vka_tex_id_tbuf, keyed by registration version (g_tver[id]) so hot texel-buffer bindings skip g_tmu and buf_feats()
int vka_tex_id_tbuf_rec(int id, int want, int storage, uint64_t *addr, uint64_t *bytes, VkFormat *fmt, uint32_t *texel) {
    static struct { int id; uint8_t want, storage, ok; uint32_t ver; uint64_t addr, bytes; VkFormat fmt; uint32_t texel; } m[2048];
    if (id <= 0 || id >= (1 << 20) || !g_tver || !VKA_ENV("DM_VK_TEX_MEMO", 1)) return vka_tex_id_tbuf(id, want, storage, addr, bytes, fmt, texel);
    uint32_t ver = atomic_load_explicit(&g_tver[id], memory_order_acquire);
    typeof(m[0]) *e = &m[(((unsigned)id * 13u) ^ ((unsigned)want * 5u) ^ (unsigned)(storage != 0)) & 2047];
    if (e->id == id && e->want == (uint8_t)want && e->storage == (uint8_t)(storage != 0) && e->ver == ver) {
        if (!e->ok) return 0;
        *addr = e->addr; *bytes = e->bytes; *fmt = e->fmt; *texel = e->texel;
        return 1;
    }
    uint64_t a = 0, n = 0; VkFormat f = VK_FORMAT_UNDEFINED; uint32_t tx = 0;
    int ok = vka_tex_id_tbuf(id, want, storage, &a, &n, &f, &tx);
    *e = (typeof(*e)){id, (uint8_t)want, (uint8_t)(storage != 0), (uint8_t)ok, ver, a, n, f, tx};
    if (ok) { *addr = a; *bytes = n; *fmt = f; *texel = tx; }
    return ok;
}

// The numeric class of the format texture ID id is viewed in (its texture view's, else its own): 1 uint, 2 sint, 0 float / normalized / depth / none. A compute shader's float
// storage image bound to an integer one is retyped (vka_draw.c img_masks, vka_shader_img_module) instead of reading it through a float view of the same size (class_twin)
int vka_tex_id_class(int id) {
    pthread_mutex_lock(&g_tmu);
    int r = 0;
    const treg_ent *e = treg_lookup(id);
    if (id > 0 && e->t.serial) {
        vka_fmt f;
        if (vka_fmt_of(e->has_v && e->v.set_format ? e->v.format : e->t.d.format, &f)) r = f.kind == 1 ? 1 : f.kind == 2 ? 2 : 0;
    }
    pthread_mutex_unlock(&g_tmu);
    return r;
}
// vka_tex_id_class for the recording thread: a memo by ID, valid while the ID was not registered again (its version: the class is its registration's format); the draws ask it for each texture they bind (vka_draw.c tex_masks, img_retype)
int vka_tex_id_class_rec(int id) {
    static struct { int id; uint32_t ver; int cls; } m[8192];
    if (id <= 0 || id >= (1 << 20) || !g_tver) return vka_tex_id_class(id);
    uint32_t ver = atomic_load_explicit(&g_tver[id], memory_order_acquire);
    typeof(m[0]) *e = &m[(unsigned)id & 8191];
    if (e->id == id && e->ver == ver) return e->cls;
    int c = vka_tex_id_class(id);
    e->id = id; e->ver = ver; e->cls = c;
    return c;
}
// The replay's own storage view of texture ID id's image as R32_UINT, its texels' 32-bit words (a 4-byte colour format without storage use of its own: B10G11R11 on
// Qualcomm's driver), for a host pass that packs the texels itself (vka_ndsr.c ndsr_fsr). The image's format list learns R32_UINT (remade once, as for a game's own R32_UINT
// view); the bindless table is not written. VK_NULL_HANDLE when the format is not of 4-byte texels or the view cannot be made
VkImageView vka_tex_id_view_bits(int id, VkCommandBuffer cb, VkImageLayout *layout) {
    if (layout) *layout = VK_IMAGE_LAYOUT_GENERAL;
    return id_view(id, cb, 1, 1, NULL, VK_FORMAT_R32_UINT, NULL, NULL);   // (dim 1: 2D)   //
}
// a shader image declared in format decl (vka_imgdecl.h), viewed in decl when it has the texel size of the format the texture is viewed in (the shader reads the
// texel's bits as decl, as the console's raw loads do); unbound otherwise, as Vulkan leaves a view in another format undefined there
VkImageView vka_tex_id_view_decl(int id, VkCommandBuffer cb, uint8_t dim, int storage, VkFormat decl, VkFormat *actual) { t_vl_run = 1; VkImageView v = id_view(id, cb, dim, storage, NULL, decl, actual, NULL); t_vl_run = 0; return v; }
VkImageView vka_tex_id_view_decl_remake(int id, VkCommandBuffer cb, uint8_t dim, int storage, VkFormat decl, VkFormat *actual) { t_decl_remake = 1; VkImageView v = vka_tex_id_view_decl(id, cb, dim, storage, decl, actual); t_decl_remake = 0; return v; }   // make_images' remake for a declared format (vka_tex_id_decl_pending), outside the pass
// cross-format compute storage image alias copy
// Resolves the view format override (class_twin) when a shader binding's numeric class differs from vf.
// Returns 1 on success (*ovr = override format, or VK_FORMAT_UNDEFINED to use vf->vk directly), 0 if incompatible.
static int dim_view_fmt_ovr(const vka_fmt *vf, uint8_t dim, int storage, VkImageAspectFlags aspect, VkFormat *ovr) {
    int want = (dim & DMSH_VK_DIM_SINT) ? 2 : (dim & DMSH_VK_DIM_UINT) ? 1 : 0;
    int have = vf->kind == 1 ? 1 : vf->kind == 2 ? 2 : 0;
    *ovr = VK_FORMAT_UNDEFINED;
    if (want != have && !(vf->kind >= 3 && want == 0)) {
        VkFormat tw = class_twin(vf->vk, want);
        int r32 = raw32_class(VKA_ENV("DM_VK_RAW32", DM_GAME_IMAGE_RAW32) != 0, storage != 0, want, vf->bpb, vf->bw, vf->bh, aspect == VK_IMAGE_ASPECT_COLOR_BIT);
        if (r32) tw = r32 == 1 ? VK_FORMAT_R32_UINT : VK_FORMAT_R32_SINT;
        if (!tw || vf->kind > 2) return 0;
        *ovr = tw;
    }
    return 1;
}
// Computes the storage subresource (level, layer range) and view type for a registered texture ID on an image.
static int storage_subres(const treg_ent *e, const vka_img *im, uint8_t dim, uint32_t *lv, uint32_t *ly0, uint32_t *nly, int *vt_out) {
    if (!im || im->samples > 1 || im->aspect != VK_IMAGE_ASPECT_COLOR_BIT || im->is_video ||
        im->d.target == NVN_TEXTURE_TARGET_3D || im->d.target == NVN_TEXTURE_TARGET_BUFFER ||
        !(im->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT))
        return 0;
    const view_t *v = e->has_v ? &e->v : NULL;
    uint32_t l0 = v && v->set_levels ? v->base_level : 0, nl = 1;
    vksoft_view(im->base, &l0, &nl);
    l0 += im->lvk;
    uint32_t dmax = im->layers;
    uint32_t a0 = v && v->set_layers ? v->min_layer : 0;
    uint32_t na = v && v->set_layers && v->nlayers ? v->nlayers : (a0 < dmax ? dmax - a0 : 1);
    int vt = dim_view_type(dim);
    cube_view_layers(v, im, v && v->set_target ? v->target : e->t.d.target, vt == VK_IMAGE_VIEW_TYPE_CUBE || vt == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY, &a0, &na);   // as view_of
    if (l0 >= im->levels || a0 >= dmax) return 0;
    if (a0 + na > dmax) na = dmax - a0;
    if (vt < 0 || vt == VK_IMAGE_VIEW_TYPE_1D || vt == VK_IMAGE_VIEW_TYPE_1D_ARRAY || vt == VK_IMAGE_VIEW_TYPE_3D) return 0;
    if (vt == VK_IMAGE_VIEW_TYPE_CUBE || vt == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY) {
        if (im->w != im->h || im->layers < 6 || im->layers % 6 || na < 6) return 0;
        if (vt == VK_IMAGE_VIEW_TYPE_CUBE) na = 6; else na -= na % 6;
    } else if (vt == VK_IMAGE_VIEW_TYPE_2D) na = 1;
    *lv = l0; *ly0 = a0; *nly = na; if (vt_out) *vt_out = vt;
    return 1;
}
// Probes a dispatch's storage image bindings under one lock; returns 0 immediately when no read-only and written binding can alias.
int vka_tex_csa_probe(const int *tids, const uint8_t *dims, const uint8_t *rws, int nb, VkCommandBuffer cb, vka_csa_bind *out) {
    if (nb <= 0) return 0;
    if (nb > 32) nb = 32;
    uint8_t live[32] = {0}, has_map[32] = {0};
    const vka_img *owner[32] = {0};
    uint64_t ser[32] = {0};
    uintptr_t mlo[32] = {0}, mhi[32] = {0};
    treg_ent to_get[32];
    uint32_t cand = 0, get_mask = 0;

    pthread_mutex_lock(&g_tmu);
    for (int k = 0; k < nb; k++) {
        if (tids[k] <= 0) continue;
        const treg_ent *te = treg_lookup(tids[k]);
        if (!te->t.serial || treg_dead(tids[k], te)) continue;
        live[k] = 1;
        ser[k] = te->t.serial;
        mlo[k] = (uintptr_t)te->t.mem;
        mhi[k] = mlo[k] ? mlo[k] + (te->t.L.size ? (uintptr_t)te->t.L.size : 1u) : 0;
        smap_ent *se = map_get(te->t.serial);
        if (se) {
            has_map[k] = 1;
            owner[k] = se->im ? (se->im->par ? se->im->par : se->im) : NULL;
        }
    }
    for (int i = 0; i < nb; i++) {
        if (rws[i] || !live[i]) continue;
        for (int j = 0; j < nb; j++) {
            if (j == i || !rws[j] || !live[j]) continue;
            int may;
            if (has_map[i] && has_map[j]) may = owner[i] && owner[i] == owner[j];
            else if ((has_map[i] && !owner[i]) || (has_map[j] && !owner[j])) may = 0;
            else may = (ser[i] == ser[j]) || (mlo[i] && mlo[j] && mlo[i] < mhi[j] && mlo[j] < mhi[i]);
            if (may) cand |= (1u << i) | (1u << j);
        }
    }
    if (!cand) { pthread_mutex_unlock(&g_tmu); return 0; }
    for (int k = 0; k < nb; k++) {
        if (!(cand & (1u << k)) || has_map[k]) continue;
        to_get[k] = *treg_lookup(tids[k]);
        if (VKA_ENV("DM_VK_IMG_UPGRADE", 1)) to_get[k].t.d.flags |= NVN_TEXTURE_FLAGS_IMAGE;
        get_mask |= (1u << k);
    }
    if (get_mask) {
        pthread_mutex_unlock(&g_tmu);
        nvn_pool_use(1);
        for (int k = 0; k < nb; k++)
            if ((get_mask & (1u << k)) && !treg_dead(tids[k], &to_get[k])) vka_tex_get(&to_get[k].t, cb);
        nvn_pool_use(0);
        pthread_mutex_lock(&g_tmu);
    }
    memset(out, 0, (size_t)nb * sizeof *out);
    for (int k = 0; k < nb; k++) {
        if (!(cand & (1u << k))) continue;
        const treg_ent *te = treg_lookup(tids[k]);
        if (tids[k] <= 0 || !te->t.serial || treg_dead(tids[k], te)) continue;
        smap_ent *se = map_get(te->t.serial);
        vka_img *im = se ? se->im : NULL;
        if (!im) continue;
        uint32_t lv = 0, ly0 = 0, nly = 0;
        if (!storage_subres(te, im, dims[k], &lv, &ly0, &nly, NULL)) continue;
        vka_fmt vf = view_fmt(te, im);
        VkFormat ovr = VK_FORMAT_UNDEFINED;
        if (!dim_view_fmt_ovr(&vf, dims[k], 1, im->aspect, &ovr)) continue;
        VkFormat view_f = ovr ? ovr : vf.vk;
        const vka_img *ow = im->par ? im->par : im;
        uint8_t cls = (dims[k] & DMSH_VK_DIM_SINT) ? 2 : (dims[k] & DMSH_VK_DIM_UINT) ? 1 : 0;
        out[k] = (vka_csa_bind){ow->serial, (uint32_t)view_f, cls, rws[k], lv, ly0, nly};
    }
    pthread_mutex_unlock(&g_tmu);
    return 1;
}
typedef struct { VkImage img; VkImageView view; vka_imem m; } csa_res;
static vka_csa_key g_csa_k[VKA_CSA_CACHE];
static csa_res g_csa_r[VKA_CSA_CACHE];
static uint64_t g_csa_seq;
static void csa_free(void *arg) {
    csa_res *e = arg;
    if (e->view) vk.vkDestroyImageView(V.dev, e->view, NULL);
    if (e->img) vk.vkDestroyImage(V.dev, e->img, NULL);
    if (e->m.dm) vka_imem_free(&e->m);
    free(e);
}
// Copies a read-only compute storage subresource into a cached scratch image when it aliases a written storage binding.
VkImageView vka_tex_alias_copy(int id, VkCommandBuffer cb, uint8_t dim, uint32_t *used_slots, VkFormat *actual) {
    pthread_mutex_lock(&g_tmu);
    const treg_ent *te = treg_lookup(id);
    if (id <= 0 || !te->t.serial) { pthread_mutex_unlock(&g_tmu); return VK_NULL_HANDLE; }
    treg_ent e = *te;
    if (VKA_ENV("DM_VK_IMG_UPGRADE", 1)) e.t.d.flags |= NVN_TEXTURE_FLAGS_IMAGE;
    pthread_mutex_unlock(&g_tmu);
    nvn_pool_use(1); vka_img *im = treg_dead(id, &e) ? NULL : vka_tex_get(&e.t, cb); nvn_pool_use(0);
    if (!im) return VK_NULL_HANDLE;
    pthread_mutex_lock(&g_tmu);
    uint32_t l0 = 0, a0 = 0, na = 0; int vt = -1;
    if (!storage_subres(&e, im, dim, &l0, &a0, &na, &vt)) { pthread_mutex_unlock(&g_tmu); return VK_NULL_HANDLE; }
    vka_fmt vf = view_fmt(&e, im);
    VkFormat ovr = VK_FORMAT_UNDEFINED;
    if (!dim_view_fmt_ovr(&vf, dim, 1, im->aspect, &ovr)) { pthread_mutex_unlock(&g_tmu); return VK_NULL_HANDLE; }
    VkFormat view_f = ovr ? ovr : vf.vk;
    VkFormat img_f = im->f.vk;
    VkImage src_img = im->img;
    uint32_t w = (im->w >> l0) ? (im->w >> l0) : 1u, h = (im->h >> l0) ? (im->h >> l0) : 1u;
    pthread_mutex_unlock(&g_tmu);
    if (view_f == VK_FORMAT_UNDEFINED || !(feats(view_f) & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) || !src_img) return VK_NULL_HANDLE;
    vka_csa_key want = {(uint32_t)img_f, (uint32_t)view_f, (uint32_t)vt, w, h, na, 0, 1};
    uint32_t used = used_slots ? *used_slots : 0;
    int slot = vka_csa_slot_find(g_csa_k, VKA_CSA_CACHE, &want, used);
    if (slot < 0) {
        slot = vka_csa_slot_pick(g_csa_k, VKA_CSA_CACHE, used);
        if (slot < 0) return VK_NULL_HANDLE;
        csa_res old = g_csa_r[slot], nw = {0};
        VkFormat fls[2] = {img_f, view_f};
        VkImageFormatListCreateInfo fli = {VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, .viewFormatCount = 2, .pViewFormats = fls};
        VkImageCreateFlags cflags = view_f != img_f ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0;
        if (!(feats(img_f) & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) cflags |= VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
        if (vt == VK_IMAGE_VIEW_TYPE_CUBE || vt == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY) cflags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
        VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = view_f != img_f ? &fli : NULL, .flags = cflags,
            .imageType = VK_IMAGE_TYPE_2D, .format = img_f, .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = na,
            .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_STORAGE_BIT};
        VkResult r = vk.vkCreateImage(V.dev, &ci, NULL, &nw.img);
        VkMemoryRequirements mr = {0};
        if (!r) vk.vkGetImageMemoryRequirements(V.dev, nw.img, &mr);
        uint32_t mt = !r ? vka_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0) : UINT32_MAX;
        if (!r && mt == UINT32_MAX) r = VK_ERROR_OUT_OF_DEVICE_MEMORY;
        if (!r) r = vka_imem_bind(nw.img, mt, &mr, &nw.m);
        VkImageViewUsageCreateInfo vu = {VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, .usage = VK_IMAGE_USAGE_STORAGE_BIT};
        VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .pNext = (cflags & VK_IMAGE_CREATE_EXTENDED_USAGE_BIT) ? &vu : NULL,
            .image = nw.img, .viewType = (VkImageViewType)vt, .format = view_f,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, na}};
        if (!r) r = vk.vkCreateImageView(V.dev, &vi, NULL, &nw.view);
        if (r) {
            VRED_ONCE("compute storage alias: scratch image %ux%ux%u fmt %d->%d: %d", w, h, na, img_f, view_f, r);
            if (nw.view) vk.vkDestroyImageView(V.dev, nw.view, NULL);
            if (nw.img) vk.vkDestroyImage(V.dev, nw.img, NULL);
            if (nw.m.dm) vka_imem_free(&nw.m);
            return VK_NULL_HANDLE;
        }
        if (old.view || old.img) {
            csa_res *ev = malloc(sizeof *ev);
            if (ev) { *ev = old; vka_after(vka_fence_last() + 1, csa_free, ev); }
        }
        vka_img_barrier(cb, nw.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        g_csa_k[slot] = want;
        g_csa_r[slot] = nw;
    }
    g_csa_k[slot].use = ++g_csa_seq;
    if (used_slots) *used_slots |= (1u << slot);
    vka_barrier_stages(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    VkImageCopy cp = {{VK_IMAGE_ASPECT_COLOR_BIT, l0, a0, na}, {0, 0, 0},
                      {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, na}, {0, 0, 0}, {w, h, 1}};
    vk.vkCmdCopyImage(cb, src_img, VK_IMAGE_LAYOUT_GENERAL, g_csa_r[slot].img, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);
    vka_barrier_stages(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    if (actual) *actual = view_f;
    return g_csa_r[slot].view;
}

// when img_storage_upgrade or img_own swaps im->img mid-submission (id_view / vka_tex_own), redirty_ids only queues the pool slots for the next
// submission's vka_tex_prepare. Any subsequent draw or dispatch in the current submission that reads im through the bindless pool (set 1) would still see the old VkImage and
// miss the writes just recorded to the new one (NBA 2K26's static arena cubemap bake writes its working 128x128x12 cubemap as a storage image and immediately reads it through
// set 1 in the same submission to populate the crowd probe cubemap). Update every registered pool slot of im in set 1 right away (caller holds an im->holds ref, not g_tmu).
void rewrite_pool_slots_now(vka_img *im) {
    if (!g_set || !im) return;
    struct { int id; treg_ent e; } st[64], *list = st; int n = 0, cap = 64;
    pthread_mutex_lock(&g_tmu);
    for (int i = 0; i < g_ntreg; i++) {
        const treg_ent *t = treg_at(i); int id = treg_id(i);
        if (id <= 0 || id >= TREG_GPU || !t->t.serial) continue;
        smap_ent *se = map_get(t->t.serial);
        if (!se || se->im != im) continue;
        if (n == cap) {
            int nc = cap * 2;
            void *p = list == st ? malloc((size_t)nc * sizeof *list) : realloc(list, (size_t)nc * sizeof *list);
            if (!p) break;
            if (list == st) memcpy(p, st, (size_t)n * sizeof *list);
            list = p; cap = nc;
        }
        list[n].id = id; list[n].e = *t; n++;
    }
    pthread_mutex_unlock(&g_tmu);
    if (!n) return;
    enum { BATCH = 64 }; VkWriteDescriptorSet w[BATCH]; VkDescriptorImageInfo ii[BATCH]; int nw = 0;
    for (int k = 0; k < n; k++) {
        int id = list[k].id; const treg_ent *e = &list[k].e;
        if (id >= (int)(e->img ? g_nimg_slots : g_ntex_slots)) continue;
        VkImageView sv = treg_dead(id, e) ? VK_NULL_HANDLE : view_of(e, im, -1, 0, VK_FORMAT_UNDEFINED, 0, NULL);
        if (!sv) continue;
        pthread_mutex_lock(&g_tmu);
        const treg_ent *cur = treg_lookup(id);
        int same = cur && cur->t.serial == e->t.serial && cur->img == e->img;
        int put = same && slot_put_locked(e->img ? 2 : 0, id, sv, im->serial, 1);
        if (put && !e->img && g_pfb_st && sv != g_null_view) g_pfb_st[id] &= (uint8_t)~PFB_NULL;
        pthread_mutex_unlock(&g_tmu);
        if (!put) continue;
        ii[nw] = (VkDescriptorImageInfo){VK_NULL_HANDLE, sv, VK_IMAGE_LAYOUT_GENERAL};
        w[nw] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_set, .dstBinding = e->img ? 2 : 0, .dstArrayElement = (uint32_t)id, .descriptorCount = 1,
                                       .descriptorType = e->img ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &ii[nw]};
        if (++nw == BATCH) { vk.vkUpdateDescriptorSets(V.dev, (uint32_t)nw, w, 0, NULL); nw = 0; }
    }
    if (nw) vk.vkUpdateDescriptorSets(V.dev, (uint32_t)nw, w, 0, NULL);
    if (list != st) free(list);
}
static VkImageView id_view(int id, VkCommandBuffer cb, uint8_t dim, int storage, vka_img **imo, VkFormat force, VkFormat *actual, vksm_stamp *stamp) {
    int writes = wbf_view_writes(storage); storage &= VKA_VIEW_STORAGE;   // (VKA_VIEW_RO: a shader image the shader only reads)
    pthread_mutex_lock(&g_tmu);
    const treg_ent *te = treg_lookup(id);
    if (id <= 0 || !te->t.serial) { pthread_mutex_unlock(&g_tmu); return VK_NULL_HANDLE; }
    treg_ent e = *te, e0 = e;
    if (stamp) *stamp = vksm_stamp_of(g_tmap_gen, e.t.serial);   // snapshot under the registry lock
    if (storage && VKA_ENV("DM_VK_IMG_UPGRADE", 1)) e.t.d.flags |= NVN_TEXTURE_FLAGS_IMAGE;   // bound to an image slot: image intent (img_storage_upgrade)
    pthread_mutex_unlock(&g_tmu);
    nvn_pool_use(1); g_first_sampled = !storage; vka_img *im = treg_dead(id, &e) ? NULL : vka_tex_get(&e.t, cb); g_first_sampled = 0; nvn_pool_use(0);
    if (!im) return VK_NULL_HANDLE;
    pthread_mutex_lock(&g_tmu); im->holds++; pthread_mutex_unlock(&g_tmu);
    int vt = dim_view_type(dim);
    if (vt < 0) { pthread_mutex_lock(&g_tmu); im_unhold_locked(im); pthread_mutex_unlock(&g_tmu); return VK_NULL_HANDLE; }
    if (((dim & DMSH_VK_DIM_MS) != 0) != (im->samples > 1)) { pthread_mutex_lock(&g_tmu); im_unhold_locked(im); pthread_mutex_unlock(&g_tmu); return VK_NULL_HANDLE; }
    // The sampled type must be the view format's class (float / sint / uint): another class is undefined in Vulkan. The view's, not the image's: a texture view may name
    // another format of the same texel size (Ocarina of Time binds RGBA8, R11G11B10 and RGB9E5 targets as r32ui shader images). Judged by the image's format, an RGBA8
    // target's r32ui binding was given an RGBA8_UINT view (no atomics, not the shader's declared format) and an RGB9E5 one nothing
    // shared view-format helper with vka_tex_alias_copy
    vka_fmt vf = view_fmt(&e, im);
    VkFormat ovr = VK_FORMAT_UNDEFINED;
    if (force) {   // (vka_tex_id_view_bits, vka_tex_id_view_decl: a colour format of force's texel size)   // of force's size, not 4 bytes only
        if (vf.bw != 1 || vf.bh != 1 || (int)vf.bpb != vl_bytes(force) || im->aspect != VK_IMAGE_ASPECT_COLOR_BIT) { pthread_mutex_lock(&g_tmu); im_unhold_locked(im); pthread_mutex_unlock(&g_tmu); return VK_NULL_HANDLE; }
        ovr = force == vf.vk ? VK_FORMAT_UNDEFINED : force;   // the view's own format is no reinterpretation
    } else if (!dim_view_fmt_ovr(&vf, dim, storage != 0, im->aspect, &ovr)) {   // the class twin / image_raw32 override (dim_view_fmt_ovr, shared with vka_tex_alias_copy)
        pthread_mutex_lock(&g_tmu); im_unhold_locked(im); pthread_mutex_unlock(&g_tmu); return VK_NULL_HANDLE;
    }

    VkFormat need = storage ? img_view_learn_fmt(ovr ? ovr : vf.vk, im) : VK_FORMAT_UNDEFINED;   // (a storage view in a format the image's list lacks: learned, the image remade below)
    if (storage && im->m.z) { pthread_mutex_lock(&g_tmu); int owned = img_own(im, cb); pthread_mutex_unlock(&g_tmu); if (owned == 2) rewrite_pool_slots_now(im); }   // (a shader image: memory of its own before the draw writes it; vka_tex_id_storage_pending ended the pass)
    if (!storage && im->m.size >= big_min()) { pthread_mutex_lock(&g_tmu); im->nsamp++; pthread_mutex_unlock(&g_tmu); }   // (DM_VK_BIGIMG_MB: bound for sampling)
    if (storage && (!(im->usage & VK_IMAGE_USAGE_STORAGE_BIT) || need)) { pthread_mutex_lock(&g_tmu); int ok = img_storage_upgrade(im, cb, need); pthread_mutex_unlock(&g_tmu); if (!ok && !(im->usage & VK_IMAGE_USAGE_STORAGE_BIT)) { pthread_mutex_lock(&g_tmu); im_unhold_locked(im); pthread_mutex_unlock(&g_tmu); return VK_NULL_HANDLE; } if (ok == 2) rewrite_pool_slots_now(im); }
    // Bound as a shader image the shader writes (the binding's DMSH_VK_BF_RW, or a host pass's output): the GPU writes it (gpu_owned), so
    // its storage is no longer its content. Without this a CPU write near a tracked image's pages re-uploaded stale storage over what a compute pass wrote (DKB's 1x1 R16F
    // texture, re-uploaded in the level). A shader image only read is not a write (vka_wbfollow.h wbf_view_writes: Mario Tennis Fever's glyph cache)
    if (writes && !im->is_video) vka_img_written(im);
    if (!storage && !(im->usage & VK_IMAGE_USAGE_SAMPLED_BIT)) { pthread_mutex_lock(&g_tmu); im_unhold_locked(im); pthread_mutex_unlock(&g_tmu); return VK_NULL_HANDLE; }
    if (imo) *imo = im;
    // Strict (unbound rather than the image's own format) for a class reinterpretation, and for a shader image in another format than the image's: the shader declares
    // its image format, and the image's own bits in another one are not what it reads or writes
    int strict = ovr != VK_FORMAT_UNDEFINED || (storage && vf.vk != im->f.vk);
    {   // a sampled view in a format the image's list lacks: the image remade with it first (img_relist); the lock only when such a view is asked or a remake waits
        VkFormat rv = storage ? VK_FORMAT_UNDEFINED : ovr ? ovr : e.img ? vf.vk : vf.view;
        if (rv == im->f.vk || rv == raw_unorm_twin(im->f.vk)) rv = VK_FORMAT_UNDEFINED;
        if ((rv != VK_FORMAT_UNDEFINED || atomic_load_explicit(&g_rl_npend, memory_order_relaxed)) && relist_on()) { pthread_mutex_lock(&g_tmu); relist_step(im, cb, rv); pthread_mutex_unlock(&g_tmu); }
    }
    VkImageView vw = view_of(&e, im, vt, storage, ovr, strict, actual);
    // The pool table's slot: the texture's own view ("What each slot of the pool tables holds"), written only when it changes
    VkImageView sv = VK_NULL_HANDLE; int bind_view = VKA_ENV("DM_VK_POOL_SLOT_BIND", 0) != 0;
    if (g_set && vw && !force && id > 0 && id < (int)(e0.img ? g_nimg_slots : g_ntex_slots)) sv = bind_view ? vw : treg_dead(id, &e0) ? VK_NULL_HANDLE : view_of(&e0, im, -1, 0, VK_FORMAT_UNDEFINED, 0, NULL);
    pthread_mutex_lock(&g_tmu);
    int put = sv && slot_put_locked(e0.img ? 2 : 0, id, sv, im->serial, 1);
    if (put && !e0.img && g_pfb_st && sv != g_null_view) g_pfb_st[id] &= (uint8_t)~PFB_NULL;
    if (bind_view && sv) g_slot_bindw++;
    im_unhold_locked(im);
    pthread_mutex_unlock(&g_tmu);
    if (put) {
        VkDescriptorImageInfo di = {VK_NULL_HANDLE, sv, VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet wr = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_set, .dstBinding = e0.img ? 2 : 0, .dstArrayElement = (uint32_t)id, .descriptorCount = 1,
                                   .descriptorType = e0.img ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &di};
        vk.vkUpdateDescriptorSets(V.dev, 1, &wr, 0, NULL);
    }
    return vw;
}
vka_img *vka_tex_id_img(int id, VkCommandBuffer cb) {   // the image of texture ID id (DM_VK_NANSCAN), NULL = none
    pthread_mutex_lock(&g_tmu);
    const treg_ent *te = treg_lookup(id);
    if (id <= 0 || !te->t.serial) { pthread_mutex_unlock(&g_tmu); return NULL; }
    treg_ent e = *te;
    pthread_mutex_unlock(&g_tmu);
    nvn_pool_use(1); vka_img *im = treg_dead(id, &e) ? NULL : vka_tex_get(&e.t, cb); nvn_pool_use(0);
    return im;
}
// DM_VK_NANSCAN_DUMP: level 0 of texture ID id as its storage holds it now (deswizzled), written to DM_TEMP as nan-now-<serial>.blk
void vka_tex_id_dump(int id) {
    pthread_mutex_lock(&g_tmu);
    const treg_ent *te = treg_lookup(id);
    if (id <= 0 || !te->t.serial) { pthread_mutex_unlock(&g_tmu); return; }
    treg_ent e = *te;
    pthread_mutex_unlock(&g_tmu);
    vka_fmt f; if (!e.t.mem || !vka_fmt_of(e.t.d.format, &f)) return;
    uint32_t bx = (e.t.d.width + f.bw - 1) / f.bw, by = (e.t.d.height + f.bh - 1) / f.bh; size_t pitch = (size_t)bx * f.bpb, n = pitch * by;
    uint8_t *buf = malloc(n); if (!buf) return;
    nvn_pool_use(1); int bad = treg_dead(id, &e) || (e.t.pool && !nvn_pool_live(e.t.pool, NULL, NULL)) || nvn_deswizzle(&e.t.d, 0, 0, e.t.mem, buf, pitch); nvn_pool_use(0);   // (a finalized pool's storage is not read)
    if (!bad) {
        char fn[512]; snprintf(fn, sizeof fn, "%s/nan-now-%llu.blk", getenv("DM_TEMP") ? getenv("DM_TEMP") : "/data/local/tmp", (unsigned long long)e.t.serial);
        FILE *fo = fopen(fn, "wb"); if (fo) { fwrite(buf, 1, n, fo); fclose(fo); VLOG("NaN scan: texture ID %d serial %llu storage %p (pool flags %#x, layout %d): level 0 as it is now written to %s", id, (unsigned long long)e.t.serial, (void *)e.t.mem, pool_flags(e.t.pool), e.t.has_layout, fn); }
    }
    free(buf);
}
// DM_VK_NANSCAN: texture ID id's storage now against its last upload: changed with the tracker's knowledge (re-uploaded at the next submission) or without it (a missed write)
void vka_tex_id_check(int id) {
    nvn_pool_use(1); pthread_mutex_lock(&g_tmu);
    const treg_ent *te = treg_lookup(id);
    if (id <= 0 || !te->t.serial) { pthread_mutex_unlock(&g_tmu); nvn_pool_use(0); return; }
    smap_ent *e = map_get(te->t.serial); vka_img *im = e ? e->im : NULL;
    if (im && im->track && !im->gpu_owned && im->mem && im->hash && !img_pool_dead(im)) {
        uint64_t h = mem_hash(im->mem, im->L.size); int dirty = nvn_dirty_since_span(im->span, im->mem, im->L.size, im->stamp);
        static _Atomic int n; if (h != im->hash && atomic_fetch_add(&n, 1) < 32) { char why[600]; nvn_dirty_debug(im->span, im->mem, im->L.size, im->stamp, why, sizeof why);
            {   // the mapping's protection as the kernel has it (diagnostic)
                FILE *f = fopen("/proc/self/maps", "re"); char ln[512]; uintptr_t a = (uintptr_t)im->mem;
                while (f && fgets(ln, sizeof ln, f)) { unsigned long lo, hi; if (sscanf(ln, "%lx-%lx", &lo, &hi) == 2 && a >= lo && a < hi) { size_t k = strlen(why); ln[strcspn(ln, "\n")] = 0; snprintf(why + k, sizeof why - k, "; maps: %s", ln); break; } }
                if (f) fclose(f);
            }
            VLOG("NaN scan: texture ID %d serial %llu storage %p+%#llx changed since its upload; the dirty tracker %s: %s", id, (unsigned long long)im->serial, (const void *)im->mem, (unsigned long long)im->L.size, dirty ? "knows (re-upload pending)" : "MISSED it", why); }
    }
    pthread_mutex_unlock(&g_tmu); nvn_pool_use(0);
}
// What texture ID id is, for a report: its texture, the registration's view and the image (or why there is none)
void vka_tex_id_desc(int id, char *b, size_t n) {
    pthread_mutex_lock(&g_tmu);
    const treg_ent *te = treg_lookup(id);
    if (id <= 0 || !te->t.serial) { snprintf(b, n, "not registered"); pthread_mutex_unlock(&g_tmu); return; }
    treg_ent e = *te; smap_ent *m = map_get(e.t.serial); vka_img *im = m ? m->im : NULL;
    pthread_mutex_unlock(&g_tmu);
    const view_t *v = e.has_v ? &e.v : NULL;
    snprintf(b, n, "serial %llu target %d format %#x %ux%ux%u levels %u flags %#x%s; view target %d layers %u+%u format %#x; image %s %ux%ux%u layers %u usage %#x",
             (unsigned long long)e.t.serial, e.t.d.target, e.t.d.format, e.t.d.width, e.t.d.height, e.t.d.depth, e.t.d.levels, e.t.d.flags, e.img ? " (image slot)" : "",
             v && v->set_target ? v->target : -1, v && v->set_layers ? v->min_layer : 0, v && v->set_layers ? v->nlayers : 0, v && v->set_format ? v->format : 0,
             im ? "made" : m ? "refused" : "not made", im ? im->w : 0, im ? im->h : 0, im ? im->depth : 0, im ? im->layers : 0, im ? im->usage : 0);
}
// DM_VK_TEX_PEEK (vka_draw.c): a texture ID and what it stands for, with the guest storage and the image, to tell which textures share an image
void vka_tex_id_peek(int id, char *b, size_t n) {
    pthread_mutex_lock(&g_tmu);
    const treg_ent *te = treg_lookup(id);
    if (id <= 0 || !te->t.serial) { snprintf(b, n, "not registered"); pthread_mutex_unlock(&g_tmu); return; }
    treg_ent e = *te; smap_ent *m = map_get(e.t.serial); vka_img *im = m ? m->im : NULL;
    uint64_t ims = im ? im->serial : 0; const void *imm = im ? im->mem : NULL; uint32_t iw = im ? im->w : 0, ih = im ? im->h : 0, il = im ? im->layers : 0, iv = im ? im->levels : 0; int fv = im ? (int)im->f.vk : 0;
    pthread_mutex_unlock(&g_tmu);
    const view_t *v = e.has_v ? &e.v : NULL;
    snprintf(b, n, "serial %llu target %d format %#x %ux%ux%u levels %u mem %p flags %#x stride %u packaged block height %d (0 = automatic); view target %d levels %u+%u layers %u+%u; image %s serial %llu mem %p %ux%u layers %u levels %u vk %d",
             (unsigned long long)e.t.serial, e.t.d.target, e.t.d.format, e.t.d.width, e.t.d.height, e.t.d.depth, e.t.d.levels, (void *)e.t.mem, e.t.d.flags, e.t.d.stride, e.t.d.pkg_block_h,   // the layout inputs
             v && v->set_target ? v->target : -1, v && v->set_levels ? v->base_level : 0, v && v->set_levels ? v->nlevels : 0, v && v->set_layers ? v->min_layer : 0, v && v->set_layers ? v->nlayers : 0,
             im ? "made" : m ? "refused" : "not made", (unsigned long long)ims, imm, iw, ih, il, iv, fv);
}
int vka_tex_id_target(int id) {
    pthread_mutex_lock(&g_tmu);
    const treg_ent *te = treg_lookup(id);
    int t = id > 0 && te->t.serial ? (te->has_v && te->v.set_target ? te->v.target : te->t.d.target) : -1;
    pthread_mutex_unlock(&g_tmu);
    return t;
}
// A buffer texture (NVN_TEXTURE_TARGET_BUFFER, as the texture or its view names it) of texture ID id: its storage's guest address, its element count and its NVN format (the
// view's when it sets one). 0 = not a live buffer texture (vka_tbuf.c, which binds them: images are not made of them, img_create_)
int vka_tex_id_buffer(int id, uint64_t *addr, uint32_t *elems, int *format) {
    pthread_mutex_lock(&g_tmu);
    int r = 0;
    const treg_ent *e = treg_lookup(id);
    if (id > 0 && e->t.serial) {
        int target = e->has_v && e->v.set_target ? e->v.target : e->t.d.target;
        if (target == NVN_TEXTURE_TARGET_BUFFER && e->t.mem && !treg_dead(id, e)) {
            *addr = (uint64_t)(uintptr_t)e->t.mem; *elems = e->t.d.width; *format = e->has_v && e->v.set_format ? e->v.format : e->t.d.format; r = 1;
        }
    }
    pthread_mutex_unlock(&g_tmu);
    return r;
}
int vka_tex_id_storage_pending(int id) {
    pthread_mutex_lock(&g_tmu);
    const treg_ent *te = treg_lookup(id);
    smap_ent *e = id > 0 && te->t.serial ? map_get(te->t.serial) : NULL;
    int r = e && e->im && ((!(e->im->usage & VK_IMAGE_USAGE_STORAGE_BIT) && storage_able(e->im, VK_FORMAT_UNDEFINED) && !(e->im->holds - (int)e->im->rb_holds)) || e->im->m.z || e->im->rsc);   // (a zero-shared image gets memory of its own: outside the pass too)   // rsc (a scaled image is made 1x for the binding: outside the pass too); - rb_holds: a texture readback's hold does not put the upgrade off (img_storage_upgrade), so the pass is ended for it as for an image nobody holds
    pthread_mutex_unlock(&g_tmu);
    return r;
}
// A storage image already made with storage use whose format list lacks the format the shader declares (DM_VK_IMG_DECL): img_storage_upgrade remakes it with that format,
// but only outside a pass, and storage_pending above ends the pass only for an image without storage use. FINAL FANTASY TACTICS - The Ivalice Chronicles composites its UI into the
// two 1280x720 RGBA8 window targets (made at boot, storage use from their IMAGE flag) through r32ui image loads inside an attachment-less pass, so the remake never ran and every
// composite bound a view in another format (unbound on a first run; RGBA8_UINT once that pair was learned: the selection bands drew black, then red). Tried once per image and
// format (mark: the real pass, not make_images' dry one), so an image the remake refuses (held, a level child, the table full) does not end a pass at every draw. DM_VK_IMG_DECL_REMAKE=0: as before
int vka_tex_id_decl_pending(int id, VkFormat decl, int mark) {
    if (!decl || !VKA_ENV("DM_VK_IMG_DECL_REMAKE", 1)) return 0;
    static struct { uint64_t serial; VkFormat f; } tried[64]; static int ntried;
    pthread_mutex_lock(&g_tmu);
    const treg_ent *te = treg_lookup(id);
    smap_ent *e = id > 0 && te->t.serial ? map_get(te->t.serial) : NULL;
    vka_img *im = e ? e->im : NULL;
    int r = im && (im->usage & VK_IMAGE_USAGE_STORAGE_BIT) && !img_lists(im, decl) && !im->par && !im->nkids && !im->rsc && !im->m.z && im->f.kind <= 2 && !compressed(&im->f) &&
            im->holds - (int)im->rb_holds <= 1 && storage_able(im, decl);   // (one hold: the present's frame slot, which the remake takes: img_storage_upgrade t_decl_remake)
    if (!r && im && !img_lists(im, decl)) { static _Atomic int said; if (atomic_fetch_add(&said, 1) < 6)
        VLOG("texture serial %llu VkFormat %d: its list lacks the declared VkFormat %d, not remade now (storage use %d, level child %d, scaled %d, zero-shared %d, holds %d of them readbacks %d, storage able %d)",
             (unsigned long long)im->serial, im->f.vk, decl, !!(im->usage & VK_IMAGE_USAGE_STORAGE_BIT), im->par || im->nkids, !!im->rsc, !!im->m.z, im->holds, (int)im->rb_holds, storage_able(im, decl)); }
    for (int k = 0; r && k < ntried; k++) if (tried[k].serial == im->serial && tried[k].f == decl) r = 0;
    if (r && mark) { tried[ntried % 64].serial = im->serial; tried[ntried % 64].f = decl; ntried++; }   // (the dry pass only asks: marked when the remake is tried)
    pthread_mutex_unlock(&g_tmu);
    return r;
}
int vka_tex_id_pending(int id) {
    pthread_mutex_lock(&g_tmu);
    const treg_ent *te = treg_lookup(id);
    int r = id > 0 && te->t.serial && (te->t.d.target != NVN_TEXTURE_TARGET_BUFFER || VKA_ENV("DM_VK_TBUF", 1)) && !map_get(te->t.serial);
    if (!r) r = relist_pending_locked(id);   // (or its image waits to be remade with a view format in its list, outside the pass: img_relist)
    pthread_mutex_unlock(&g_tmu);
    return r;
}
// a direct combined descriptor pairs a guest sampler with a particular image view. Linear magnification, minification AND mip interpolation require
// FILTER_LINEAR for ordinary non-comparison sampling (04553/04770), or FILTER_MINMAX for min/max reduction (09598/09599). Comparison filtering is independent.
// Unpaired samplers, including the separate bindless pool, retain their guest state. One sampler ID can still filter other views in the very same draw.
_Static_assert(VKSF_LINEAR == VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT && VKSF_MINMAX == VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_MINMAX_BIT, "vka_sampfilter.h feature bits");
VkSampler vka_samp_id_rec(int id, VkFormat fmt) {
    if (id <= 0 || id >= 4096 * 8) return VK_NULL_HANDLE;   // 32,768 sampler IDs, every pool's span (bindless_init_once)
    static struct { int id; uint32_t ver; VkFormat fmt; VkSampler s; } memo[2048];
    typeof(memo[0]) *m = &memo[((unsigned)id + 31u * (unsigned)fmt) & 2047];
    int use_memo = g_sver && VKA_ENV("DM_VK_TEX_MEMO", 1);
    uint32_t ver = use_memo ? atomic_load_explicit(&g_sver[id], memory_order_acquire) : 0;
    if (use_memo && m->id == id && m->ver == ver && m->fmt == fmt && m->s) return m->s;
    pthread_mutex_lock(&g_tmu);
    VkSampler s = VK_NULL_HANDLE;
    if (id < g_nsreg) {   // sampler chosen by the view format
        if (id >= g_nsres) { int n = g_nsreg; g_sres = realloc(g_sres, (size_t)n * sizeof *g_sres); memset(g_sres + g_nsres, 0, (size_t)(n - g_nsres) * sizeof *g_sres); g_nsres = n; }
        const samp_par *p = &g_sreg[id];   // sampler chosen by the view format
        unsigned required = fmt == VK_FORMAT_UNDEFINED ? 0 : vksf_required(p, V.minmax);
        int nearest = required && !(feats(fmt) & required);
        if (!(s = g_sres[id][nearest])) {
            if (nearest) {
                samp_par n = *p;
                vksf_nearest(&n);
                s = sampler_of(&n);
                static unsigned notes; if (s && notes < 8) { notes++; VLOG("sampler ID %d: VkFormat %d does not support its filter (min %u, mag %u); nearest sampling for this view", id, fmt, p->minf, p->magf); }
            } else s = sampler_of(p);
            g_sres[id][nearest] = s;
        }
    }
    pthread_mutex_unlock(&g_tmu);
    if (use_memo) *m = (typeof(*m)){id, ver, fmt, s};   // sampler chosen by the view format
    return s;
}
// combined image+sampler descriptor memo for the recording thread (avoids separate buffer check, view lookup, frame/fence queries, and sampler lookup on cache hit)
typedef struct { int tid, sid; uint8_t dim; uint32_t tver, sver, gen; vka_img *im; VkImageView v; VkSampler s; vksm_stamp stamp; } ismemo;
static ismemo g_ism[4096];
int vka_tex_img_samp_rec(int tid, int sid, VkCommandBuffer cb, uint8_t dim, uint64_t frame, uint64_t fence, VkImageView *out_v, VkSampler *out_s) {
    if (tid <= 0 || tid >= (1 << 20) || sid < 0 || sid >= 4096 * 8) return 0;   // 32,768 sampler IDs, every pool's span (bindless_init_once)
    if (g_tisbuf && atomic_load_explicit(&g_tisbuf[tid], memory_order_acquire)) return 0;
    int use_memo = g_tver && g_sver && VKA_ENV("DM_VK_TEX_MEMO", 1);
    ismemo *m = &g_ism[(((unsigned)tid * 131u) ^ ((unsigned)sid * 17u) ^ (unsigned)dim) & 4095];
    uint32_t gen = use_memo ? atomic_load_explicit(&g_tgen, memory_order_acquire) : 0;
    uint32_t tver = use_memo ? atomic_load_explicit(&g_tver[tid], memory_order_acquire) : 0;
    uint32_t sver = (use_memo && sid) ? atomic_load_explicit(&g_sver[sid], memory_order_acquire) : 0;
    if (use_memo && m->tid == tid && m->sid == sid && m->dim == dim && m->tver == tver && m->sver == sver && m->gen == gen &&
        vksm_stamp_valid(g_tmap_gen, m->stamp) && !in_fb(m->im)) {
        if (m->im->last_frame != frame) m->im->last_frame = frame;
        if (m->im->last_fence != fence) m->im->last_fence = fence;
        *out_v = m->v; *out_s = m->s;
        return 1;
    }
    VkFormat fmt = VK_FORMAT_UNDEFINED;
    VkImageView v = vka_tex_id_view_samp_rec(tid, sid, cb, dim, 0, &fmt);
    if (!v) return 0;
    VkSampler s = sid ? vka_samp_id_rec(sid, fmt) : VK_NULL_HANDLE;
    if (!s) s = vka_samp_default();
    if (use_memo) {
        const vmemo *vm = vm_slot(tid, dim);
        if (vm->id == tid && vm->dim == dim && vm->ver == tver && vm->gen == gen && vm->im && !in_fb(vm->im))
            *m = (ismemo){tid, sid, dim, tver, sver, gen, vm->im, v, s, vm->stamp};
    }
    *out_v = v; *out_s = s;
    return 1;
}

// DM_VK_TEX_PEEK: the registered sampler's wrap modes (NVN enums: 0 clamp 1 repeat 2 mirror clamp 3 mirror clamp to edge 4 mirror clamp to border 5 clamp to border 6 mirrored repeat
// 7 clamp to edge), filters, lod range and border as the replay resolves the ID now, with the registration's version
void vka_samp_peek(int id, char *out, size_t n) {
    pthread_mutex_lock(&g_tmu);
    if (id > 0 && id < g_nsreg) { const samp_par *p = &g_sreg[id];
        snprintf(out, n, "wrap %d,%d,%d filter min %d mag %d lod %g..%g bias %g aniso %g border %g,%g,%g,%g version %u cached %s", p->ws, p->wt, p->wr, p->minf, p->magf, p->lod_min, p->lod_max, p->lod_bias, p->aniso,
                 p->border[0], p->border[1], p->border[2], p->border[3], g_sver ? (unsigned)g_sver[id] : 0u, id < g_nsres && (g_sres[id][0] || g_sres[id][1]) ? "yes" : "no"); }
    else snprintf(out, n, "sampler ID %d not registered (default clamp sampler)", id);
    pthread_mutex_unlock(&g_tmu);
}
// DM_VK_IMG_DUMP=<w>x<h>[,<VkFormat number>] (live, with a ctl `screenshot`): level 0 of every live image of that size (and format) is copied to a host buffer outside a render pass
// (vka_tex_dump_record, on the present's command buffer, as the screenshot's copy) and written by vka_tex_dump_done as imgdump-<serial>-<w>x<h>-vk<format>.bin beside the screenshot: the raw
// blocks (compressed formats) or texels, rows top to bottom, no padding. At most 24 images and 64 MiB
static struct { int n; struct { uint64_t serial; uint32_t w, h; int vkf; VkDeviceSize off, len; } e[24]; VkBuffer buf; VkDeviceMemory mem; uint8_t *map; } g_idump;
void vka_tex_dump_record(VkCommandBuffer cb, const char *spec) {
    unsigned W = 0, H = 0; int F = 0;
    if (g_idump.n || !spec || sscanf(spec, "%ux%u,%d", &W, &H, &F) < 2) return;
    vka_img *ims[24]; int n = 0; VkDeviceSize tot = 0;
    pthread_mutex_lock(&g_tmu);
    for (int id = 0; id < g_ntreg && n < 24; id++) {
        const treg_ent *te = treg_at(id); if (!te->t.serial) continue;
        smap_ent *m = map_get(te->t.serial); vka_img *im = m ? m->im : NULL;
        if (!im || !im->img || !im->inited || im->w != W || im->h != H || im->samples != 1 || im->aspect != VK_IMAGE_ASPECT_COLOR_BIT || !im->f.bpb || (F && (int)im->f.vk != F)) continue;
        int dup = 0; for (int i = 0; i < n; i++) dup |= ims[i] == im;
        if (dup) continue;
        VkDeviceSize len = (VkDeviceSize)((im->w + im->f.bw - 1) / im->f.bw) * ((im->h + im->f.bh - 1) / im->f.bh) * im->f.bpb;
        if (tot + len > (64u << 20)) break;
        ims[n] = im; g_idump.e[n].serial = im->serial; g_idump.e[n].w = im->w; g_idump.e[n].h = im->h; g_idump.e[n].vkf = (int)im->f.vk; g_idump.e[n].off = tot; g_idump.e[n].len = len; tot += len; n++;
    }
    pthread_mutex_unlock(&g_tmu);
    if (!n) { VLOG("ctl: img dump: no live image %ux%u%s", W, H, F ? " of that format" : ""); return; }
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = tot, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VkMemoryRequirements mr; void *map = NULL;
    if (vk.vkCreateBuffer(V.dev, &bi, NULL, &g_idump.buf)) { VLOG("ctl: img dump: no buffer of %llu bytes", (unsigned long long)tot); return; }
    vk.vkGetBufferMemoryRequirements(V.dev, g_idump.buf, &mr);
    uint32_t mt = vka_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = mt};
    if (mt == UINT32_MAX || vk.vkAllocateMemory(V.dev, &ai, NULL, &g_idump.mem) || vk.vkBindBufferMemory(V.dev, g_idump.buf, g_idump.mem, 0) || vk.vkMapMemory(V.dev, g_idump.mem, 0, VK_WHOLE_SIZE, 0, &map)) {
        if (g_idump.mem) vk.vkFreeMemory(V.dev, g_idump.mem, NULL);
        vk.vkDestroyBuffer(V.dev, g_idump.buf, NULL); g_idump.buf = VK_NULL_HANDLE; g_idump.mem = VK_NULL_HANDLE; VLOG("ctl: img dump: no host-visible memory"); return; }
    g_idump.map = map;
    vka_barrier(cb);
    for (int i = 0; i < n; i++) {
        VkBufferImageCopy r = {g_idump.e[i].off, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {ims[i]->w, ims[i]->h, 1}};   // tightly packed rows
        vk.vkCmdCopyImageToBuffer(cb, ims[i]->img, VK_IMAGE_LAYOUT_GENERAL, g_idump.buf, 1, &r);
    }
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
    vk.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    g_idump.n = n;
}
void vka_tex_dump_done(VkFence fence, const char *dir) {   // after the present's submission
    if (!g_idump.n) return;
    int n = g_idump.n; g_idump.n = 0;
    if (vk.vkWaitForFences(V.dev, 1, &fence, VK_TRUE, 2000000000ull)) VLOG("ctl: img dump: the copy did not finish in 2 s");
    else for (int i = 0; i < n; i++) {
        char p[1200]; snprintf(p, sizeof p, "%s/imgdump-%llu-%ux%u-vk%d.bin", dir, (unsigned long long)g_idump.e[i].serial, g_idump.e[i].w, g_idump.e[i].h, g_idump.e[i].vkf);
        FILE *f = fopen(p, "wb");
        if (f && fwrite(g_idump.map + g_idump.e[i].off, 1, g_idump.e[i].len, f) == g_idump.e[i].len) VLOG("ctl: img dump: image serial %llu %ux%u VkFormat %d, %llu bytes → %s", (unsigned long long)g_idump.e[i].serial, g_idump.e[i].w, g_idump.e[i].h, g_idump.e[i].vkf, (unsigned long long)g_idump.e[i].len, p);
        else VLOG("ctl: img dump: cannot write %s", p);
        if (f) fclose(f);
    }
    vk.vkUnmapMemory(V.dev, g_idump.mem); vk.vkFreeMemory(V.dev, g_idump.mem, NULL); vk.vkDestroyBuffer(V.dev, g_idump.buf, NULL);
    g_idump.buf = VK_NULL_HANDLE; g_idump.mem = VK_NULL_HANDLE; g_idump.map = NULL;
}
VkSampler vka_samp_default(void) {
    static VkSampler s;
    if (!s) { VkSamplerCreateInfo ci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                         .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .maxLod = 0.25f};
              vk.vkCreateSampler(V.dev, &ci, NULL, &s); }
    return s;
}
