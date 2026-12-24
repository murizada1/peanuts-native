// The command header layout is taken from the first command list that walks in one, not from the first list generated.
// Mario Kart 8 Deluxe (SDK 4.4.0): the render thread generated a list before the game's first RequestUpdate whose third command was zeroed; taking the layout from it
// left the SDK 6 headers read in the newer layout, no DeviceSink was found and the game was silent. Also check recovery with the other supported headers and sinks.
// Bastion (SDK 5.4.0): its first list, two commands with the SDK 6 header whose first has ID 0x14 and 0x14 bytes, walks in the SDK 8–20 layout too and must decide nothing.
#include "../hle.h"
#include <assert.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include "../hle_audren.c"
int dm_guest_ptr4; void *(*dm_guest_low_alloc)(size_t); void *(*dm_guest_code)(const char *);   // a 64-bit game
int dm_audren_served(void) { return 0; }   // the host's audio renderer service (hle_audren_svc.c), not served here

// nxnative 18b435ac38 / a334797d12, more than one audio renderer (the stubs and tests of the two commits; capture and up_3_2 take the renderer)
enum { SAMPLES = 240, NMIX = 8, NCMD = 6 };
// test_renderer_blocks: the renderer each appended block came from; the output holds what it is given and plays none of it
static int blocks_on; static gbuf *blocks[AR_MAX][NBUF]; static int blocks_n[AR_MAX];
static void blocks_exec(void *obj, void *state);
void *guest_sym(const char *name) { return blocks_on && strstr(name, "ExecuteAudioRendererRendering") ? (void *)blocks_exec : NULL; }
void *objmap_get(const void *key) { (void)key; return NULL; }
void objmap_put(const void *key, void *value) { (void)key; (void)value; }
void *objmap_del(const void *key) { (void)key; return NULL; }
void *dm_guest_thread_spawn(void (*fn)(void *), void *arg, int prio, size_t stack) { (void)fn; (void)arg; (void)prio; (void)stack; return NULL; }
void dm_guest_thread_join(void *tt) { (void)tt; }
uint64_t now_ns(void) { return 0; }
module_t *module_of(const void *p) { (void)p; return NULL; }   // ar_open names the call site
__thread _Atomic int dm_host_work;   // dm.h's host-work count (hle_thread.c), which the render lock's waiters raise: test_renderer_blocks runs the render thread's loop
void *dm_pcmout_open(int ch) { (void)ch; return NULL; }
void dm_pcmout_close(void *k) { (void)k; }
void dm_pcmout_start(void *k) { (void)k; }
int dm_pcmout_append(void *k, void *b) {   // test_renderer_blocks keeps the blocks
    (void)k;
    if (!blocks_on) return 0;
    int r = ar_index(t_ar); blocks[r][blocks_n[r]++] = b;
    if (blocks_n[r] == NBUF) atomic_store(&t_ar->open, 0);
    return 1;
}
void *dm_pcmout_released(void *k) { (void)k; return NULL; }
void dm_pcmout_wait(void *k, int ms) { (void)k; (void)ms; }
void hle_bind_system_event(void *ev, int ac) { (void)ev; (void)ac; }
void hle_clear_system_event(void *ev) { (void)ev; }
uint32_t hle_dup_readable_handle(uint32_t h) { return h; }

static int32_t mix[NMIX * SAMPLES];   // the enum moved up, before the stubs
_Alignas(8) static uint8_t list[0x20 + NCMD * 0x148];
static uint8_t *put(uint8_t *q, int sdk, int id, int size) {
    memset(q, 0, (size_t)size);
    if (sdk == 21) { q[0] = 1; q[1] = (uint8_t)id; *(int16_t *)(q + 2) = (int16_t)size; }
    else {
        *(uint32_t *)q = 0xcafebabeu;
        if (sdk <= 6) { *(int16_t *)(q + 4) = (int16_t)size; *(int16_t *)(q + 6) = (int16_t)id; q[0x10] = 1; }
        else { q[4] = 1; q[5] = (uint8_t)id; *(int16_t *)(q + 6) = (int16_t)size; }
    }
    return q + size;
}
static size_t build(int sdk, int ncmd) {
    memset(list, 0, sizeof list);
    *(uint32_t *)(list + 4) = (uint32_t)ncmd; *(const int32_t **)(list + 8) = mix; *(uint32_t *)(list + 0x14) = SAMPLES; *(uint32_t *)(list + 0x18) = 48000;
    uint8_t *q = list + 0x20;
    for (int i = 0; i < ncmd - 1; i++) q = put(q, sdk, 6, 0x40);
    int id = sdk <= 5 ? 0xf : sdk == 6 ? 0x10 : sdk == 21 ? 0x14 : 0x13;
    uint8_t *sink = q; q = put(q, sdk, id, sdk == 4 ? 0x130 : sdk == 5 ? 0x138 : sdk == 21 ? 0x140 : 0x148);
    int count = sdk <= 5 ? 0x120 : sdk == 21 ? 0x128 : 0x130;
    *(uint32_t *)(sink + count) = 2;
    if (sdk == 4) { sink[0x124] = 0; sink[0x125] = 1; }
    else { *(int16_t *)(sink + count + 4) = 0; *(int16_t *)(sink + count + 6) = 1; }
    return (size_t)(q - list);
}

static void test_headers(void) {
    const int sdks[] = {4, 5, 6, 16, 21};
    for (size_t i = 0; i < sizeof sdks / sizeof *sdks; i++) {
        _Alignas(8) uint8_t aligned[0x40], wire[0x41]; uint8_t *q = wire + 1;
        int sdk = sdks[i], id = sdk == 21 ? 0x14 : 0x10;
        g_hdr6 = sdk <= 6; g_hdr21 = sdk == 21;
        put(aligned, sdk, id, sizeof aligned); memcpy(q, aligned, sizeof aligned);
        assert(cmd_size(q) == sizeof aligned && cmd_id(q) == id && cmd_on(q));
        assert(cmd_ok(q, q + sizeof aligned));
        // Header and body truncation must fail before any field or next-command read.
        for (size_t n = 0; n < sizeof aligned; n++) assert(!cmd_ok(q, q + n));
        const int16_t invalid[] = {0, -1, 4, 0x41};
        for (size_t n = 0; n < sizeof invalid / sizeof *invalid; n++) {
            memcpy(q + (sdk == 21 ? 2 : sdk <= 6 ? 4 : 6), invalid + n, sizeof *invalid);
            assert(!cmd_ok(q, q + sizeof aligned));
        }
    }
    g_hdr6 = g_hdr21 = 0;
    int16_t out[FRAME_MAX * 2];
    for (size_t n = 0; n < 0x20; n++) assert(capture(&g_ar[0], list, n, out) == 0);
}

static void test(int sdk, int incomplete) {
    // render_once starts with ID 0x14 for SDK 20+ (the Span version of GenerateCommand), 0x13 otherwise.
    g_sink_id = sdk == 21 ? 0x14 : 0x13;
    for (int s = 0; s < SAMPLES; s++) { mix[s] = 1000; mix[SAMPLES + s] = -1000; }
    int16_t out[FRAME_MAX * 2];

    // An empty startup list must not choose a layout either.
    size_t n = build(sdk, NCMD);
    *(uint32_t *)(list + 4) = 0;
    assert(capture(&g_ar[0], list, 0x20, out) == 0);
    if (incomplete) {
        // The third command is zeroed, as Mario Kart 8 Deluxe's first list was. Several such frames must leave detection open.
        n = build(sdk, NCMD);
        memset(list + 0x20 + 2 * 0x40, 0, 0x40);
        for (int i = 0; i < 3; i++) assert(capture(&g_ar[0], list, n, out) == 0);
        assert(!g_hdr6 && !g_hdr21 && !g_sink4);
    }
    if (sdk == 5) {
        // Bastion's first list: a 0x14-byte command of ID 0x14, then a 0x28-byte one of ID 0xa: in the SDK 8–20 layout the IDs read as sizes, and both still walk
        memset(list, 0, sizeof list);
        *(uint32_t *)(list + 4) = 2; *(const int32_t **)(list + 8) = mix; *(uint32_t *)(list + 0x14) = SAMPLES; *(uint32_t *)(list + 0x18) = 48000;
        uint8_t *q = put(list + 0x20, 5, 0x14, 0x14); q = put(q, 5, 0xa, 0x28);
        assert(capture(&g_ar[0], list, (size_t)(q - list), out) == 0);
        assert(!g_hdr6 && !g_hdr21 && !g_sink4);
    }

    // SDK 21 starts with short valid lists: detect its header before the first full list's sink scan.
    n = build(sdk, sdk == 21 ? 2 : NCMD);
    int got = capture(&g_ar[0], list, n, out);
    assert(g_hdr6 == (sdk <= 6) && g_hdr21 == (sdk == 21) && g_sink4 == (sdk <= 5) && g_sink5 == (sdk == 5));
    assert(g_sink_id == (sdk <= 5 ? 0xf : sdk == 6 ? 0x10 : sdk == 21 ? 0x14 : 0x13));
    assert(got == SAMPLES);
    for (int s = 0; s < SAMPLES; s++) assert(out[2 * s] == 1000 && out[2 * s + 1] == -1000);
    n = build(sdk, NCMD);
    assert(capture(&g_ar[0], list, n, out) == SAMPLES);   // detection stays valid for later full frames
}

// Malformed lists after layout selection must leave the histogram/sink scan pending
// and must never produce PCM, even when a valid sink precedes the malformed tail.
static void test_malformed(int sdk, int bad) {
    g_sink_id = sdk == 21 ? 0x14 : 0x13;
    int16_t out[FRAME_MAX * 2];
    size_t n = build(sdk, NCMD);
    *(uint32_t *)(list + 4) = 1;
    assert(capture(&g_ar[0], list, 0x20 + 0x40, out) == 0);   // select the layout without a sink or histogram
    int sink_id = g_sink_id;
    n = build(sdk, NCMD);
    if (bad < 2) memset(list + 0x20 + (size_t)bad * 0x40, 0, 0x40);
    else { *(uint32_t *)(list + 4) = NCMD + 1; memset(list + n, 0, 0x40); n += 0x40; }
    for (size_t i = 0; i < sizeof out / sizeof *out; i++) out[i] = 1234;

    FILE *log = tmpfile(); assert(log);
    fflush(stderr); int saved = dup(STDERR_FILENO); assert(saved >= 0);
    assert(dup2(fileno(log), STDERR_FILENO) >= 0);
    int got = capture(&g_ar[0], list, n, out);
    fflush(stderr); assert(dup2(saved, STDERR_FILENO) >= 0); close(saved);
    char text[2048]; assert(fseek(log, 0, SEEK_SET) == 0); size_t bytes = fread(text, 1, sizeof text - 1, log); text[bytes] = 0; fclose(log);
    assert(got == 0);
    assert(!strstr(text, "by command ID:"));
    assert(strstr(text, "malformed"));
    assert(g_sink_id == sink_id && !g_sink4 && !g_sink5);
    for (size_t i = 0; i < sizeof out / sizeof *out; i++) assert(out[i] == 1234);

    // A subsequent valid full list still discovers the SDK 4/5 sink and yields stereo.
    n = build(sdk, NCMD);
    for (int i = 0; i < SAMPLES; i++) { mix[i] = 700; mix[SAMPLES + i] = -900; }
    assert(capture(&g_ar[0], list, n, out) == SAMPLES);
    for (int i = 0; i < SAMPLES; i++) assert(out[2 * i] == 700 && out[2 * i + 1] == -900);
    // Validation also applies after the histogram has already been logged.
    *(uint32_t *)(list + 4) = NCMD + 1; memset(list + n, 0, 0x40);
    assert(capture(&g_ar[0], list, n + 0x40, out) == 0);
}

// Disgaea 4 Complete+ (SDK 7.4): DeviceSink is ID 0x10, and the list also holds other commands of ID 0x13, SDK 16's DeviceSink ID.
static void test_sink_id_taken(void) {
    g_sink_id = 0x13;
    for (int s = 0; s < SAMPLES; s++) { mix[s] = 1000; mix[SAMPLES + s] = -1000; }
    size_t n = build(16, NCMD);
    uint8_t *q = list + 0x20; int16_t out[FRAME_MAX * 2];
    for (int i = 0; i < 2; i++) q[i * 0x40 + 5] = 0x13;
    q[(NCMD - 1) * 0x40 + 5] = 0x10;
    assert(capture(&g_ar[0], list, n, out) == SAMPLES);
    assert(g_sink_id == 0x10 && !g_hdr6 && !g_hdr21 && !g_sink4);
    for (int s = 0; s < SAMPLES; s++) assert(out[2 * s] == 1000 && out[2 * s + 1] == -1000);
}

static void test_histogram(void) {
    // 64 IDs x 1000 commands need 566 bytes of histogram text, more than its 512-byte buffer.
    // Disabled commands keep this a formatter test without dereferencing sink payloads.
    enum { COUNT = 64000, SIZE = 8 };
    size_t len = 0x20 + COUNT * SIZE;
    uint8_t *cl = calloc(1, len); assert(cl);
    *(uint32_t *)(cl + 4) = COUNT;
    for (int i = 0; i < COUNT; i++) { uint8_t *q = cl + 0x20 + i * SIZE; put(q, 16, i / 1000, SIZE); q[4] = 0; }
    FILE *log = tmpfile(); assert(log);
    fflush(stderr); int saved = dup(STDERR_FILENO); assert(saved >= 0);
    assert(dup2(fileno(log), STDERR_FILENO) >= 0);
    int16_t out[FRAME_MAX * 2]; assert(capture(&g_ar[0], cl, len, out) == 0);
    fflush(stderr); assert(dup2(saved, STDERR_FILENO) >= 0); close(saved);
    char text[2048]; assert(fseek(log, 0, SEEK_SET) == 0); size_t bytes = fread(text, 1, sizeof text - 1, log); text[bytes] = 0; fclose(log);
    const char *hist = strstr(text, "by command ID:"); assert(hist);
    hist += strlen("by command ID:");
    const char *end = strchr(hist, '\n'); assert(end && end - hist <= 512);
    assert(strstr(hist, " 0×1000 1×1000"));
    free(cl);
}

// nxnative 18b435ac38. Two renderers open at once: an SDK call that names only the system finds its own renderer, and a system not seen yet is the one open renderer whose system is not known
static void test_two_renderers(void) {
    uint8_t x, y, z; memset(g_ar, 0, sizeof g_ar);
    g_ar[0].handle[0] = &x; g_ar[1].handle[0] = &y;
    assert(ar_of_sys(&z) == NULL);   // two unknown: not a guess
    g_ar[0].sys = &x;
    assert(ar_of_sys(&x) == &g_ar[0]);
    assert(ar_of_sys(&y) == &g_ar[1] && g_ar[1].sys == &y);
    assert(ar_of_sys(&y) == &g_ar[1]);
    assert(ar_of_sys(&z) == NULL);   // no renderer left to be it
    // The 3:2 upsampler's history is each renderer's own: frames of one do not reach the other's output
    int32_t quiet[2 * 160] = {0}, loud[2 * 160], out[2 * 240];
    for (int i = 0; i < 2 * 160; i++) loud[i] = 20000;
    memset(g_ar, 0, sizeof g_ar);
    assert(up_3_2(&g_ar[0], loud, 160, out) == 240);
    assert(up_3_2(&g_ar[1], quiet, 160, out) == 240);
    for (int i = 0; i < 2 * 240; i++) assert(out[i] == 0);
    memset(g_ar, 0, sizeof g_ar);
}

// nxnative a334797d12 (its issue #1336). AudioOut queues a block's pointer and copies its samples when the sound card asks, so a block is the renderer's own until it comes back released.
// Renderer 0 queues all its blocks and none plays; renderer 1 then renders (blocks_exec marks each frame with its renderer) and renderer 0's blocks must still hold its samples.
// The render thread here is paced by the clock (now_ns stands still, so each of its frames waits for its 5 ms slot: about 0.3 s for the two renderers)
static void blocks_exec(void *obj, void *state) {
    (void)obj; (void)state;
    for (int i = 0; i < SAMPLES * 2; i++) t_ar->frame[i] = (int16_t)(ar_index(t_ar) + 1);
    t_ar->frame_n = SAMPLES;
}
static void test_renderer_blocks(void) {
    blocks_on = 1;
    for (int r = 0; r < 2; r++) { atomic_store(&g_ar[r].open, 1); render_main(&g_ar[r]); }
    blocks_on = 0;
    for (int r = 0; r < 2; r++) {
        assert(blocks_n[r] == NBUF);
        for (int i = 0; i < NBUF; i++) {
            const int16_t *s = blocks[r][i]->ptr;
            assert(blocks[r][i]->size == SAMPLES * 4);
            for (int j = 0; j < SAMPLES * 2; j++) assert(s[j] == r + 1);
        }
    }
    memset(g_ar, 0, sizeof g_ar);
}

// A 32-bit SDK (Pikmin 3 Deluxe, engine/host/a32): the AudioRenderSystem's offset in AudioRendererImpl and Update's lock are read off ARM32 code, as the AArch64 forms are read off
// AArch64 code. The instructions here are written by hand in the shape the decoders look for (an add of r0 and the offset, then a bl; for Update, a bl to a PLT stub); the SDK 16 offsets (+0x60, an SdkMutexType at +0x1f0) taken for it made every render fail with 0x40299, nothing signaled the renderer
// event, and the game's sound thread waited for it while the boot loading screen stayed up
static void test_a32_decoders(void) {
    static const uint32_t impl[] = {0xE92D4070, 0xE24DD010, 0xE1A06001, 0xE2804030, 0xE1A00004, 0xE3A01000, 0xEB000000};
    size_t off = 0; int os = -1;
    assert(impl_off_a32(impl, 7, &off) && off == 0x30);
    static const uint32_t nothing[] = {0xE92D4070, 0xEB000000, 0xE2804030};   // a branch first: no offset
    assert(!impl_off_a32(nothing, 3, &off));
    // Update: push, sub sp, four moves, add r8, r0, #0x124 (a rotated immediate), mov r9, r0, mov r0, r8, two nops, bl the stub (word 12).
    // The stub: add ip, pc, #0; add ip, ip, #0; ldr pc, [ip, #8]! → the GOT word 4 words after it, LockMutex's guest address
    uint32_t upd[24] = {0xE92D47F0, 0xE24DD008, 0xE1A04001, 0xE1A05002, 0xE1A06003, 0xE1A07001, 0xE2808F49, 0xE1A09000, 0xE1A00008, 0xE320F000, 0xE320F000,
                        0xEB000000 | ((16 - 11 - 2) & 0xffffff), 0, 0, 0, 0, 0xE28FC000, 0xE28CC000, 0xE5BCF008, 0, 0x1234};
    assert(update_lock_a32(upd, 0x1234, 0x5678, &off, &os) && off == 0x124 && os == 1);
    upd[20] = 0x5678; assert(update_lock_a32(upd, 0x1234, 0x5678, &off, &os) && off == 0x124 && os == 0);   // SdkMutexType::Lock
    upd[20] = 0x9abc; assert(!update_lock_a32(upd, 0x1234, 0x5678, &off, &os));   // another function: no lock found
    printf("a32 decoders: ok\n");
}

// A 32-bit SDK's command list (Pikmin 3 Deluxe): pointers of 4 bytes in the list's header (0x18 bytes, sdk+0x1a1c6c CommandListProcessor::Setup) and in DeviceSink (ID 0x10,
// 0x130 bytes: input count +0x11c, input indices +0x120 as s16, sdk+0x1924ac GenerateDeviceSinkCommand). Read at the 64-bit offsets, no list walked and the game was silent
static void test_a32_list(void) {
    dm_guest_ptr4 = 1;
    int32_t *m = mmap((void *)0x20000000, sizeof mix, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); assert(m != MAP_FAILED && (uintptr_t)m < 0x100000000ull);
    for (int s = 0; s < SAMPLES; s++) { m[2 * SAMPLES + s] = 100 + s; m[5 * SAMPLES + s] = -100 - s; }
    memset(list, 0, sizeof list);
    *(uint32_t *)(list + 4) = NCMD; *(uint32_t *)(list + 8) = (uint32_t)(uintptr_t)m; *(uint32_t *)(list + 0xc) = NMIX; *(uint32_t *)(list + 0x10) = SAMPLES; *(uint32_t *)(list + 0x14) = 48000;
    uint8_t *q = list + 0x18;
    for (int i = 0; i < NCMD - 1; i++) q = put(q, 16, 6, 0x34);
    uint8_t *sink = q; q = put(q, 16, 0x10, 0x130);
    *(uint32_t *)(sink + 0x11c) = 2; *(int16_t *)(sink + 0x120) = 2; *(int16_t *)(sink + 0x122) = 5;
    int16_t out[FRAME_MAX * 2] = {0};
    assert(capture(&g_ar[0], list, (size_t)(q - list), out) == SAMPLES);
    for (int s = 0; s < SAMPLES; s++) assert(out[2 * s] == 100 + s && out[2 * s + 1] == -100 - s);
    printf("a32 command list: ok\n");
}
// The 32-bit SDK 4.4.0 (New Super Mario Bros. U Deluxe): the same list header, the SDK 6 command header, and DeviceSink of ID 0xf and 0x128 bytes with the input indices as bytes at
// +0x120 (sdk+0x1b9564). Its ID 0x10 is another command, which is in the list here: taken as the sink it has no inputs, and the game was silent
static void test_a32_list_sdk4(void) {
    dm_guest_ptr4 = 1;
    int32_t *m = mmap((void *)0x20000000, sizeof mix, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); assert(m != MAP_FAILED && (uintptr_t)m < 0x100000000ull);
    for (int s = 0; s < SAMPLES; s++) { m[2 * SAMPLES + s] = 100 + s; m[5 * SAMPLES + s] = -100 - s; }
    memset(list, 0, sizeof list);
    *(uint32_t *)(list + 4) = NCMD; *(uint32_t *)(list + 8) = (uint32_t)(uintptr_t)m; *(uint32_t *)(list + 0xc) = NMIX; *(uint32_t *)(list + 0x10) = SAMPLES; *(uint32_t *)(list + 0x14) = 48000;
    uint8_t *q = list + 0x18;
    for (int i = 0; i < NCMD - 2; i++) q = put(q, 4, 6, 0x34);
    q = put(q, 4, 0x10, 0x130);
    uint8_t *sink = q; q = put(q, 4, 0xf, 0x128);
    *(uint32_t *)(sink + 0x11c) = 2; sink[0x120] = 2; sink[0x121] = 5;
    int16_t out[FRAME_MAX * 2] = {0};
    for (int frame = 0; frame < 2; frame++) {   // the layout is found once and kept
        memset(out, 0, sizeof out);
        assert(capture(&g_ar[0], list, (size_t)(q - list), out) == SAMPLES);
        for (int s = 0; s < SAMPLES; s++) assert(out[2 * s] == 100 + s && out[2 * s + 1] == -100 - s);
    }
    printf("a32 command list, SDK 4: ok\n");
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--a32")) { test_a32_list(); return 0; }
    { pid_t pid = fork(); assert(pid >= 0); if (!pid) { test_a32_list(); fflush(stdout); _exit(0); } int st; assert(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && !WEXITSTATUS(st)); }
    { pid_t pid = fork(); assert(pid >= 0); if (!pid) { test_a32_list_sdk4(); fflush(stdout); _exit(0); } int st; assert(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && !WEXITSTATUS(st)); }
    test_a32_decoders();
    test_two_renderers();
    test_renderer_blocks();
    if (argc == 2 && !strcmp(argv[1], "--histogram")) { test_histogram(); return 0; }
    if (argc == 2 && !strcmp(argv[1], "--malformed")) { test_malformed(16, 0); return 0; }
    if (argc == 2 && !strcmp(argv[1], "--sink-id")) { test_sink_id_taken(); return 0; }
    test_headers();
    pid_t taken = fork(); assert(taken >= 0);
    if (!taken) { test_sink_id_taken(); _exit(0); }
    int taken_status; assert(waitpid(taken, &taken_status, 0) == taken);
    assert(WIFEXITED(taken_status) && WEXITSTATUS(taken_status) == 0);
    const int sdks[] = {4, 5, 6, 16, 21};
    for (size_t i = 0; i < sizeof sdks / sizeof *sdks; i++) for (int scenario = 0; scenario <= 4; scenario++) {
        // Each renderer format starts in a fresh process, including capture's one-time layout and sink detection.
        pid_t pid = fork(); assert(pid >= 0);
        if (!pid) {
            if (scenario <= 1) test(sdks[i], scenario);
            else test_malformed(sdks[i], scenario - 2);
            _exit(0);
        }
        int status; assert(waitpid(pid, &status, 0) == pid);
        assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
    test_histogram();
    puts("audren layout: two renderers, renderers' own blocks, bounded histograms, malformed-list rejection, unaligned and truncated headers, SDK 4/5/6/16/21 stereo PCM and empty/incomplete startup recovery passed");
    return 0;
}
