// Frame generation backends (vka_framegen.c): what makes the generated frames between two game frames. vka_framegen.c keeps everything they share (settings, the
// window texture's copy, pacing, command-buffer slots, the submit, the outputs the present shows) and asks a backend only to load, to be made for a size, for the
// image a game frame is copied into, to record the generated frames, and to be freed. LSFG (Lossless Scaling's, lsfg/, needs the player's Lossless.dll) is one.
// The pure part (no Vulkan) is tested by engine/host/tests/t_android_fgbackend.c.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum { VKA_FG_LSFG, VKA_FG_ZEROFG, VKA_FG_NBACKENDS };
enum { VKA_FG_ASK_AUTO, VKA_FG_ASK_LSFG, VKA_FG_ASK_ZEROFG, VKA_FG_ASK_UNKNOWN };

// DM_FG_BACKEND: lsfg, zerofg, or auto (unset or empty: auto). Any other value is unknown and treated as auto (the caller says so in the log)
static inline int vka_fg_backend_ask(const char *e) {
    if (!e || !*e || !strcmp(e, "auto")) return VKA_FG_ASK_AUTO;
    if (!strcmp(e, "lsfg")) return VKA_FG_ASK_LSFG;
    if (!strcmp(e, "zerofg")) return VKA_FG_ASK_ZEROFG;
    return VKA_FG_ASK_UNKNOWN;
}

// The backends to try, in order, into order[]; the first one that loads runs. built[b]: backend b is in this build. auto: LSFG first (it runs only when the
// player's Lossless.dll loads), then ZeroFG. A backend asked for by name is the only one tried, so a player who asks for LSFG never gets ZeroFG behind their back.
// Returns how many (0: nothing asked for is in this build)
static inline int vka_fg_backend_order(int ask, const int built[VKA_FG_NBACKENDS], int order[VKA_FG_NBACKENDS]) {
    int n = 0;
    if (ask == VKA_FG_ASK_LSFG) { if (built[VKA_FG_LSFG]) order[n++] = VKA_FG_LSFG; return n; }
    if (ask == VKA_FG_ASK_ZEROFG) { if (built[VKA_FG_ZEROFG]) order[n++] = VKA_FG_ZEROFG; return n; }
    if (built[VKA_FG_LSFG]) order[n++] = VKA_FG_LSFG;
    if (built[VKA_FG_ZEROFG]) order[n++] = VKA_FG_ZEROFG;
    return n;
}

static inline const char *vka_fg_backend_name(int b) { return b == VKA_FG_LSFG ? "lsfg" : b == VKA_FG_ZEROFG ? "zerofg" : "none"; }
static inline const char *vka_fg_ask_name(int ask) { return ask == VKA_FG_ASK_LSFG ? "lsfg" : ask == VKA_FG_ASK_ZEROFG ? "zerofg" : "auto"; }

// The backend's state (vka_framegen.c F.state: 0 not tried, 1 ready, -1 unavailable) once frame generation is switched off: a failure is forgotten, so the next
// on picks again (the player may have fixed what failed, or chosen another generator); a ready backend stays loaded
static inline int vka_fg_state_when_off(int state) { return state < 0 ? 0 : state; }

// A choice made while the game runs (the in-game panel: nxhost_framegen_backend_set): live is the ask it set (-1: none since the start), cur the ask the running
// backend was picked with (-1: none picked yet). 1 when the running backend must be dropped and picked again with live; an unknown live value never switches
static inline int vka_fg_backend_switch(int live, int cur) {
    if (live < 0 || live == VKA_FG_ASK_UNKNOWN || cur < 0) return 0;
    return live != cur;
}

// ZeroFG (third_party/zerofg) allows 1 to 8 frame contexts. Its 1.3 engine has one algorithm context whatever the index (src/zerofg.cc, context_count = 1)
// and ignores the index it is given: each record takes the next copy of the descriptor sets it writes, round robin over frame_context_count copies
// (src/df/df_context.cc, slot_ = (slot_ + 1) % frame_contexts_). So the count must cover every record that can still be in flight: vka_framegen.c waits for a
// slot's fence before reusing it, so at most VKA_FG_ZFG_SLOTS slots x VKA_FG_ZFG_GENS generated frames = 6 records. vka_fg_zfg_context still passes a distinct
// index per record (slot * VKA_FG_ZFG_GENS + g), which INTEGRATION.md asks for and an engine that honours the index would need
enum { VKA_FG_ZFG_SLOTS = 2, VKA_FG_ZFG_GENS = 3, VKA_FG_ZFG_CONTEXTS = VKA_FG_ZFG_SLOTS * VKA_FG_ZFG_GENS, VKA_FG_ZFG_MAX_CONTEXTS = 8 };
static inline uint32_t vka_fg_zfg_context(unsigned slot, size_t g) { return (uint32_t)slot * VKA_FG_ZFG_GENS + (uint32_t)g; }
// generated frame g of ng sits at (g + 1) / (ng + 1) between the two game frames: 0.5 at x2, 1/3 and 2/3 at x3, 0.25, 0.5 and 0.75 at x4
static inline float vka_fg_zfg_phase(size_t g, size_t ng) { return (float)(g + 1) / (float)(ng + 1); }
// game frame count lives in ring image count & 1 with sequence count + 1: strictly increasing and never 0 (0 tells ZeroFG "unknown", a full record every time), so
// the pair (count - 1, count) starts where the last pair ended and ZeroFG reuses its work
static inline unsigned vka_fg_zfg_ring(uint64_t count) { return (unsigned)(count & 1); }
static inline uint64_t vka_fg_zfg_sequence(uint64_t count) { return count + 1; }
// The device's effective Vulkan version, which ZeroFG checks against its floor (1.3): the lower of the version the replay's instance asks for (vka_dev.c: 1.4 when
// the loader has it, else 1.3) and the physical device's
static inline uint32_t vka_fg_effective_api(uint32_t instance_version, uint32_t device_version) {
    const uint32_t v13 = (1u << 22) | (3u << 12), v14 = (1u << 22) | (4u << 12);   // VK_API_VERSION_1_3, VK_API_VERSION_1_4
    uint32_t app = instance_version >= v14 ? v14 : v13;
    return app < device_version ? app : device_version;
}

#if defined(VK_VERSION_1_0) && defined(NX_LSFG)   // (after vka.h)
#include "lsfg/lsfg.h"   // LSFG_MAX_GENERATIONS (the outputs), lsfg_dbg_img
// One backend. vka_framegen.c makes the outputs (RGBA8 storage images the present shows, LSFG_MAX_GENERATIONS of them) and calls it on the present thread
typedef struct {
    const char *name;   // "lsfg", "zerofg": the log and the status line
    int slots;          // command-buffer slots it allows in flight (at most vka_framegen.c's NFG)
    int uses_flow;      // DM_LSFG_FLOW changes what it makes (a change rebuilds it)
    int (*load)(char *why, int n);   // once: the device check (and Lossless.dll for LSFG). 0 = it cannot run here, why says it
    int (*build)(VkExtent2D e, int flow, vka_img *const outs[LSFG_MAX_GENERATIONS], VkImageView views[LSFG_MAX_GENERATIONS]);   // made for frames of e
    void (*begin)(VkCommandBuffer cb);   // first in each frame's command buffer, before the copy into input (may be NULL)
    VkImage (*input)(uint64_t count);   // the image (GENERAL layout) game frame count is copied into
    // after that copy, in cb: up to ng generated frames between game frames count - 1 and count into outs[0..ng); returns how many it recorded. slot: the
    // command-buffer slot (0..slots), whose previous submission is complete
    size_t (*record)(VkCommandBuffer cb, unsigned slot, uint64_t count, int warm, size_t ng);
    void (*free)(void);   // the GPU is done with it (vka_queue_idle); also after a failed build
    int (*debug_images)(lsfg_dbg_img *out, int max);   // DM_LSFG_DUMP's extra images, or NULL
} vka_fg_backend;
#endif
