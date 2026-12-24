/* The app's host running a 32-bit game (pack.tsv: arch a32) through the a32 runtime: modules loaded below 4 GB, the
   OS layer's svcs and the rest through the host's own svc_dispatch, host-replaced SDK functions (the HLE_FORCE table,
   matched by their 32-bit names) bound to bridge addresses, whose calls a32_bridge.c makes as the host function's. */
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../dm.h"
#include "../hle.h"
#include "../plat/plat.h"
#include "a32_bridge.h"
#include "a32_hostsigs.h"   /* generated at build time from engine/host's HLE_FORCE declarations (packer/a32/hostsigs.py) */
#include "a32_load.h"
#include "a32_start.h"

static a32_rt g_rt; static a32_os g_os; static a32_ctx g_main;

void a32_host_log(const char *fmt, ...) {
    char b[1024]; va_list a; va_start(a, fmt); vsnprintf(b, sizeof b, fmt, a); va_end(a);
    LOG("%s", b);
}
/* ---- where each thread of the game is (DM_A32_WHERE=<seconds>: logged that often): the svc or host function it is in, from where in the game ---- */
enum { WHERE_MAX = 64 };
static struct { _Atomic(const char *) what; _Atomic uint32_t num, lr, sp, spc, slr; _Atomic int in; pid_t tid; } g_where[WHERE_MAX];
static _Atomic int g_nwhere; static int g_where_on;
static __thread int t_where = -1;
static void where_enter(const char *what, uint32_t num, uint32_t lr, uint32_t sp) {
    if (!g_where_on) return;
    if (t_where < 0) { int i = atomic_fetch_add(&g_nwhere, 1); if (i >= WHERE_MAX) { t_where = WHERE_MAX; return; } t_where = i; g_where[i].tid = gettid(); }
    if (t_where >= WHERE_MAX) return;
    g_where[t_where].what = what; g_where[t_where].num = num; g_where[t_where].lr = lr; g_where[t_where].sp = sp; g_where[t_where].in = 1;
}
static void where_leave(void) { if (g_where_on && t_where >= 0 && t_where < WHERE_MAX) g_where[t_where].in = 0; }
/* a thread running the game's code, sampled: the guest pc of the translation it is in, and its lr (r14 is x14) */
static void where_sig(int sig, siginfo_t *si, void *uc) {
    (void)sig; (void)si;
    if (t_where < 0 || t_where >= WHERE_MAX) return;
    ucontext_t *u = uc; a32_module *m = NULL;
    g_where[t_where].spc = a32_guest_pc_of(&g_rt, (const void *)(uintptr_t)PLAT_UC_PC(u), &m);
    g_where[t_where].slr = (uint32_t)PLAT_UC_X(u, 14);
}
/* the game's code addresses on a guest stack: a backtrace to read with the disassembly */
static void guest_stack(uint32_t sp, char *bt, size_t n) {
    size_t o = 0; uint32_t seen = 0;
    for (uint32_t a = sp, w; a - sp < 0x400 && seen < 12 && o < n - 40; a += 4) {
        if (plat_mem_read(a, &w, sizeof w)) break;
        a32_module *m = a32_module_of(&g_rt, w);
        if (m && w - m->base < m->code_lo + 4 * m->table_n) { o += (size_t)snprintf(bt + o, n - o, " %s+%#x", m->name, w - m->base); seen++; }
    }
    bt[o] = 0;
}
static void *where_watch(void *p) {
    unsigned s = (unsigned)(uintptr_t)p;
    for (;;) {
        sleep(s);
        int n = atomic_load(&g_nwhere); if (n > WHERE_MAX) n = WHERE_MAX;
        for (int i = 0; i < n; i++) if (!g_where[i].in) {
            char out[400]; int o = 0;
            for (int k = 0; k < 6 && o < (int)sizeof out - 60; k++) {
                g_where[i].spc = 0; syscall(SYS_tgkill, getpid(), g_where[i].tid, SIGRTMIN + 5); usleep(15000);
                uint32_t pc = g_where[i].spc, lr = g_where[i].slr; a32_module *pm = a32_module_of(&g_rt, pc), *lm = a32_module_of(&g_rt, lr);
                o += snprintf(out + o, sizeof out - (size_t)o, " %s+%#x(lr %s+%#x)", pm ? pm->name : "?", pm ? pc - pm->base : pc, lm ? lm->name : "?", lm ? lr - lm->base : lr);
            }
            LOG("a32: where: thread %d samples%s", g_where[i].tid, out);
        }
        for (int i = 0; i < n; i++) {
            uint32_t lr = g_where[i].lr; a32_module *m = a32_module_of(&g_rt, lr);
            if (g_where[i].in) {
                char bt[512]; guest_stack(g_where[i].sp, bt, sizeof bt);
                LOG("a32: where: thread %d in %s %#x, from %s+%#x; stack%s", g_where[i].tid, g_where[i].what, g_where[i].num, m ? m->name : "?", m ? lr - m->base : lr, bt);
            }
            else LOG("a32: where: thread %d running the game's code (last %s %#x from %s+%#x)", g_where[i].tid, g_where[i].what, g_where[i].num, m ? m->name : "?", m ? lr - m->base : lr);
        }
    }
    return NULL;
}
static void where_start(void) {
    const char *e = getenv("DM_A32_WHERE"); unsigned s = e ? (unsigned)atoi(e) : 0;
    if (!s) return;
    g_where_on = 1; pthread_t t;
    struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_sigaction = where_sig; sa.sa_flags = SA_SIGINFO | SA_RESTART; sigemptyset(&sa.sa_mask);
    sigaction(SIGRTMIN + 5, &sa, NULL);
    if (!pthread_create(&t, NULL, where_watch, (void *)(uintptr_t)s)) pthread_detach(t);
}

/* What a 64-bit game's SVC gate leaves for whoever looks at a stopped thread (hle_thread.c): x0 to x30, then at 96 to 99 nzcv, fpsr, fpcr and the guest's sp.
   Behind it the thread's own registers, which guest_context reads */
typedef struct { uint64_t regs[100]; const a32_ctx *c; } svc_frame;
static __thread a32_ctx *t_svc;   /* the guest thread whose svc this is */

int a32_host_svc(a32_ctx *c, uint32_t num) {
    if (num == 0x26) {   /* Break: where the game gives up */
        char bt[512]; guest_stack(c->r[13], bt, sizeof bt); a32_module *m = a32_module_of(&g_rt, c->r[14]);
        LOG("a32: Break(%#x, %#x, %#x) from %s+%#x; stack%s", c->r[0], c->r[1], c->r[2], m ? m->name : "?", m ? c->r[14] - m->base : c->r[14], bt);
    }
    a32_ctx *prev = t_svc; t_svc = c;
    where_enter("svc", num, c->r[14], c->r[13]); int r = a32_os_svc(&g_os, c, num); where_leave(); t_svc = prev; return r; }
int a32_host_undef(a32_ctx *c, uint32_t word) { return a32_os_undef(&g_os, c, word); }
int a32_host_svc64(uint32_t num, uint64_t *x) {
    uint64_t svc_dispatch(int, uint64_t *, uint64_t); void thr_svc_enter(uint64_t *, uint64_t), thr_svc_leave(void);
    svc_frame f; memset(&f, 0, sizeof f);
    memcpy(f.regs, x, 8 * sizeof *x);
    if ((f.c = t_svc)) f.regs[99] = f.c->r[13];
    thr_svc_enter(f.regs, 0); svc_dispatch((int)num, f.regs, 0); thr_svc_leave();
    memcpy(x, f.regs, 8 * sizeof *x);
    return 1;
}
/* guest_code_hook: a thread in translated code is between two of the game's instructions, or a few of the host's into one. Also called from a signal handler */
static int in_translation(uint64_t pc) {
    for (int i = 0; i < g_rt.n_mods; i++) if (pc - (uint64_t)(uintptr_t)g_rt.mods[i].code < g_rt.mods[i].code_size) return 1;
    return 0;
}
/* guest_context_hook: svcGetThreadContext3's ThreadContext for a 32-bit thread (a collector that scans the stopped threads' registers and stacks reads it): r0 to r14 in
   r[0] to r[14], pc and CPSR, d0 to d31 in v[0] to v[15]. In translated code r0 to r14 are the host's w0 to w14, and x28 is the thread's block */
static void guest_context(void *out, const uint64_t *svc, const uint64_t *x, uint64_t pc) {
    struct { uint64_t r[29], fp, lr, sp, pc; uint32_t pstate, pad; uint64_t d[64]; uint32_t fpcr, fpsr; uint64_t tpidr; } *o = out;
    const a32_ctx *c = svc ? ((const svc_frame *)(const void *)svc)->c : x ? (const a32_ctx *)(uintptr_t)x[28] : NULL;
    if (!c) return;
    for (int i = 0; i < 15; i++) o->r[i] = svc ? c->r[i] : (uint32_t)x[i];
    uint32_t at = svc ? c->next_pc : a32_guest_pc_of(&g_rt, (const void *)(uintptr_t)pc, NULL);
    o->pc = at & ~1u; o->pstate = c->nzcv | (at & 1) << 5 | 0x10; o->sp = o->r[13]; o->lr = o->r[14];
    memcpy(o->d, c->d, sizeof c->d); o->fpcr = c->fpscr; o->tpidr = c->tpidrurw;
}

/* the force table by name (a hash over plat_table("swforce")) */
static const hle_force_ent *g_force; static unsigned g_nforce, *g_fidx, g_fmask;
static unsigned fnv(const char *s) { unsigned h = 2166136261u; while (*s) h = (h ^ (unsigned char)*s++) * 16777619u; return h; }
static void force_index(void) {
    unsigned long sz; g_force = (const hle_force_ent *)plat_table("swforce", &sz);
    g_nforce = g_force ? (unsigned)(sz / sizeof *g_force) : 0;
    unsigned cap = 16; while (cap < 2 * g_nforce + 16) cap <<= 1;
    g_fidx = calloc(cap, sizeof *g_fidx); g_fmask = cap - 1;
    for (unsigned i = 0; i < g_nforce; i++) {
        unsigned j = fnv(g_force[i].name) & g_fmask;
        while (g_fidx[j]) j = (j + 1) & g_fmask;
        g_fidx[j] = i + 1;
    }
}
static const hle_force_ent *force_ent(const char *n) {
    for (unsigned j = fnv(n) & g_fmask; g_fidx[j]; j = (j + 1) & g_fmask)
        if (!strcmp(g_force[g_fidx[j] - 1].name, n)) return &g_force[g_fidx[j] - 1];
    return NULL;
}
static const char *force_name(const char *n) { const hle_force_ent *e = force_ent(n); return e ? e->name : NULL; }
/* the 64-bit name a 32-bit mangled name is spelled as: size_t / uint64_t (j / y) are m there, ptrdiff_t / int64_t (i / x)
   l; identifiers (<length><name>) untouched (packer/a32/bridge_names.py does the same the other way). The force table's
   entry when exactly one spelling is in it */
const char *a32_force_name64(const char *n32) {
    if (!g_force) force_index();
    const char *hit = force_name(n32);
    if (hit) return hit;
    size_t len = strlen(n32);
    int pos[12], np = 0;
    for (size_t i = 2; i < len && np < 12;) {
        if (n32[i] >= '0' && n32[i] <= '9') { size_t k = 0; while (i < len && n32[i] >= '0' && n32[i] <= '9') k = 10 * k + (size_t)(n32[i++] - '0'); i += k; continue; }
        if (strchr("jyix", n32[i])) pos[np++] = (int)i;
        i++;
        if (n32[i - 1] >= 'a' && n32[i - 1] <= 'z' && n32[i - 2] == 'L') while (n32[i] >= '0' && n32[i] <= '9') i++;   /* L<type><number>E: a template's number, no length */
    }
    if (!np) return NULL;
    char buf[1024];
    if (len >= sizeof buf) return NULL;
    const char *found = NULL;
    for (unsigned mask = 1; mask < 1u << np; mask++) {   /* each subset of the positions widened */
        memcpy(buf, n32, len + 1);
        for (int b = 0; b < np; b++) if (mask >> b & 1) buf[pos[b]] = strchr("jy", n32[pos[b]]) ? 'm' : 'l';
        const char *f = force_name(buf);
        if (f) { if (found && found != f) return NULL; found = f; }
    }
    return found;
}

/* a bridge slot: the guest's name, the host function's, and the call's plan (a32_bridge.h), made when it is bound; why: why it cannot be made */
typedef struct { char *name32; const char *name64; a32_bridge plan; const char *why; _Atomic int called; } slot_t;
/* 1 at the first call only; a later one reads (a game's thread makes thousands of host calls a frame, several threads the same one) */
static int first_call(_Atomic int *called) { return !atomic_load_explicit(called, memory_order_relaxed) && !atomic_exchange(called, 1); }
static slot_t *g_slot; static int g_slots, g_slot_cap;

static const a32_hostsig *hostsig(const char *name64) {   /* the generated table is sorted by name */
    int lo = 0, hi = (int)(sizeof a32_hostsigs / sizeof *a32_hostsigs) - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2, c = strcmp(a32_hostsigs[mid].name, name64);
        if (!c) return &a32_hostsigs[mid];
        if (c < 0) lo = mid + 1; else hi = mid - 1;
    }
    return NULL;
}

static uint32_t bind(void *user, const char *name, int flags) {
    (void)user;
    const char *n64 = a32_force_name64(name);
    if (!n64 && (flags & (A32_BIND_DEFINED | A32_BIND_WEAK))) return 0;
    if (g_slots == g_slot_cap) {
        g_slot_cap = g_slot_cap ? 2 * g_slot_cap : 1024;
        g_slot = realloc(g_slot, sizeof *g_slot * (size_t)g_slot_cap);
        if (!g_slot) die("a32: out of memory");
    }
    if (4u * (uint32_t)g_slots >= g_rt.bridge_hi - g_rt.bridge_lo) die("a32: more bridge slots than the bridge page holds");
    slot_t *s = &g_slot[g_slots]; memset(s, 0, sizeof *s);
    s->name32 = strdup(name); s->name64 = n64 ? n64 : "(defined by no module)";
    if (!n64) s->why = "no module defines it and the host does not replace it";
    else {
        const a32_hostsig *sig = hostsig(n64);
        const hle_force_ent *e = force_ent(n64);
        if (!sig) s->why = "the host's declaration of it was not read (packer/a32/hostsigs.py)";
        else s->why = a32_bridge_plan(&s->plan, name, sig->ret, sig->params, e->fn);
    }
    return g_rt.bridge_lo + 4 * (uint32_t)g_slots++;
}

/* the guest registers of a fault, what lr is, and the return addresses on the guest stack */
static void guest_state(void *addr, const uint32_t *r) {
    fprintf(stderr, "[dm] a32: guest r0-r3 %#x %#x %#x %#x r4-r7 %#x %#x %#x %#x r8-r12 %#x %#x %#x %#x %#x sp %#x lr %#x\n", r[0], r[1], r[2], r[3], r[4], r[5],
            r[6], r[7], r[8], r[9], r[10], r[11], r[12], r[13], r[14]);
    a32_module *lm = a32_module_of(&g_rt, r[14]);
    if (lm) fprintf(stderr, "[dm] a32: guest lr is %s+%#x\n", lm->name, r[14] - lm->base);
    uint32_t fa = (uint32_t)(uintptr_t)addr;   /* a bridge address read as data: the name bound there (a data symbol the host replaces by name, or a function used as an object) */
    if ((uintptr_t)addr == fa && fa - g_rt.bridge_lo < 4u * (uint32_t)g_slots)
        fprintf(stderr, "[dm] a32: %#x is the bridge address of %s\n", fa, g_slot[(fa - g_rt.bridge_lo) / 4].name32);
    /* words on the guest stack (the main thread's or any other's) that point into a module: return addresses among them, a backtrace to read with the disassembly */
    uint32_t sp = r[13], seen = 0;
    fprintf(stderr, "[dm] a32: guest stack from %#x:", sp);
    for (uint32_t o = 0, w; o < 0x800 && seen < 24; o += 4) {
        if (plat_mem_read(sp + o, &w, sizeof w)) break;   /* an uncommitted page (nonzero: not copied): the scan ends there */
        a32_module *wm = a32_module_of(&g_rt, w);
        if (wm && w - wm->base < wm->code_lo + 4 * wm->table_n) { fprintf(stderr, " [sp+%#x] %s+%#x", o, wm->name, w - wm->base); seen++; }
    }
    fprintf(stderr, "\n");
}

/* a fault in translated code: the guest instruction and registers to the log, before the crash report (it never claims the fault) */
static int fault_where(void *addr, int is_write, void *uc) {
    ucontext_t *u = uc;
    a32_module *m = NULL;
    uint32_t pc = a32_guest_pc_of(&g_rt, (const void *)(uintptr_t)PLAT_UC_PC(u), &m);
    if (!pc) return 0;
    const uint64_t *x = (const uint64_t *)&PLAT_UC_X(u, 0);
    fprintf(stderr, "[dm] a32: the fault (%s %p) is in the translation of %s+%#x (guest %#x)\n", is_write ? "write" : "read", addr, m->name,
            pc - m->base, pc);
    uint32_t r[15]; for (int i = 0; i < 15; i++) r[i] = (uint32_t)x[i];
    guest_state(addr, r);
    return 0;
}

/* ---- the host calling the game's functions (guest_sym): thunks (a32_bridge.h) that run them on the calling guest thread ---- */
static __thread a32_ctx *t_cur;   /* the guest thread whose bridge call this host thread is making */

/* a crash inside a host function: the game's call that led there (the registers it passed, its lr and stack). The crash report alone names only the host's side */
static void crash_from_call(void *addr) {
    if (!t_cur) return;
    fprintf(stderr, "[dm] a32: the crash is in a host function the game called\n");
    guest_state(addr, t_cur->r);
}
static pthread_mutex_t g_thunk_mu = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_thunk_fn[A32_THUNKS]; static char *g_thunk_name[A32_THUNKS]; static int g_nthunks;

/* the 32-bit spelling of a 64-bit name: each long (m, l) as int (j, i) or long long (y, x), outside identifiers; a unique match */
static uint32_t sym_narrowed(const char *n64) {
    uint32_t a = a32_sym(&g_rt, n64);
    if (a || strncmp(n64, "_Z", 2)) return a;
    size_t len = strlen(n64);
    int pos[9], np = a32_narrow_positions(n64, pos, 9);
    if (np > 8) return 0;
    char buf[1024];
    if (!np || len >= sizeof buf) return 0;
    uint32_t found = 0; int n = 1;
    for (int b = 0; b < np; b++) n *= 3;
    for (int code = 1; code < n; code++) {   /* each position kept, narrowed to 32 bits or spelled as 64 */
        memcpy(buf, n64, len + 1);
        for (int b = 0, k = code; b < np; b++, k /= 3)
            if (k % 3) buf[pos[b]] = n64[pos[b]] == 'm' ? (k % 3 == 1 ? 'j' : 'y') : (k % 3 == 1 ? 'i' : 'x');
        uint32_t f = a32_sym(&g_rt, buf);
        if (f) { if (found && found != f) return 0; found = f; }
    }
    return found;
}

/* the thunk of guest function fn (made at its first request) */
static void *thunk_for(uint32_t fn, const char *name) {
    pthread_mutex_lock(&g_thunk_mu);
    int i = 0;
    while (i < g_nthunks && g_thunk_fn[i] != fn) i++;
    if (i == g_nthunks) {
        if (i == A32_THUNKS) die("a32: more of the game's functions called by the host than thunks (%d)", A32_THUNKS);
        g_thunk_fn[i] = fn; g_thunk_name[i] = strdup(name); g_nthunks++;
        LOG("a32: the host calls the game's %s (%#x) through thunk %d", name, fn, i);
    }
    pthread_mutex_unlock(&g_thunk_mu);
    return a32_thunk(i);
}

static uint32_t thunk_guest(int i) { return g_thunk_fn[i]; }   /* 0 for one not given; written before the thunk's address leaves thunk_for */

static void *guest_code(const char *name) { uint32_t a = sym_narrowed(name); return a ? (void *)(uintptr_t)a : NULL; }   /* dm_guest_code */

static void *sym_fallback(const char *name) {
    if (!strncmp(name, "_ZTV", 4) || !strncmp(name, "_ZTI", 4) || !strncmp(name, "_ZTS", 4)) return NULL;   /* data, not a function */
    uint32_t fn = sym_narrowed(name);
    return fn ? thunk_for(fn, name) : NULL;
}

static void *callback_thunk(uint32_t fn) {   /* a guest function handed to the host as a callback (a parameter of kind F) */
    a32_module *m = a32_module_of(&g_rt, fn);
    char name[64]; snprintf(name, sizeof name, "callback %s+%#x", m ? m->name : "?", m ? fn - m->base : fn);
    return thunk_for(fn, name);
}

/* ---- the game calling a host function it got as a pointer (a stand-in): NVN's, from nvnBootstrapLoader / nvnDeviceGetProcAddress ---- */
typedef struct { uint64_t host; const char *name; a32_bridge plan; const char *why; _Atomic int called; } far_t;
static far_t *g_far; static uint32_t g_far_mask;
static pthread_once_t g_far_once = PTHREAD_ONCE_INIT;

static void far_index(void) {   /* every NVN function the host gives by name, by its host address */
    const hle_force_ent *boot = force_ent("nvnBootstrapLoader");
    size_t n = sizeof a32_nvnsigs / sizeof *a32_nvnsigs, cap = 1;
    while (cap < 2 * n) cap <<= 1;
    g_far = calloc(cap, sizeof *g_far); g_far_mask = (uint32_t)cap - 1;
    if (!g_far) die("a32: out of memory");
    int planned = 0, refused = 0;
    for (size_t i = 0; boot && i < n; i++) {
        const a32_hostsig *s = &a32_nvnsigs[i];
        if (!s->name[0]) continue;
        void *fn = ((void *(*)(const char *))boot->fn)(s->name);
        if (!fn) continue;
        uint64_t h = (uint64_t)(uintptr_t)fn;
        uint32_t j = (uint32_t)(h >> 2) & g_far_mask;
        while (g_far[j].host && g_far[j].host != h) j = (j + 1) & g_far_mask;
        if (g_far[j].host) continue;   /* two names, one function (a shared stub): the first name's plan */
        g_far[j].host = h; g_far[j].name = s->name;
        g_far[j].why = a32_bridge_plan(&g_far[j].plan, s->name, s->ret, s->params, fn);
        if (g_far[j].why) refused++; else planned++;
    }
    LOG("a32: %d NVN functions callable by a 32-bit game, %d not (%s)", planned, refused, boot ? "nvnBootstrapLoader's" : "no nvnBootstrapLoader");
}

/* ---- host functions the game's code calls as void fn(void *): a host-started guest thread's entry (hle_guestthread.c) ---- */
enum { ENTRIES = 16 };
static struct { uint64_t host; a32_bridge plan; } g_entry[ENTRIES];
static _Atomic int g_nentry;   /* entries are added under g_entry_mu, the count after the entry; a32_host_miss reads without it */
static pthread_mutex_t g_entry_mu = PTHREAD_MUTEX_INITIALIZER;
static void *guest_entry(void (*fn)(void *)) {
    uint64_t h = (uint64_t)(uintptr_t)fn; uint32_t tok;
    if (!a32_proxy_guest(h, &tok)) die("a32: no stand-in for a host thread entry");
    pthread_mutex_lock(&g_entry_mu);
    int i = 0, n = g_nentry; while (i < n && g_entry[i].host != h) i++;
    if (i == n) {
        if (n == ENTRIES) die("a32: more host thread entries than %d", ENTRIES);
        if (a32_bridge_plan(&g_entry[i].plan, "host entry", "v", "p", fn)) die("a32: no plan for a host thread entry");
        g_entry[i].host = h; atomic_store_explicit(&g_nentry, n + 1, memory_order_release);
    }
    pthread_mutex_unlock(&g_entry_mu);
    return (void *)(uintptr_t)tok;
}
static void *guest_malloc(size_t n) { static void *(*m)(size_t); if (!m) m = guest_sym("malloc"); void *p = m ? m(n) : NULL; if (!p) die("a32: the game's malloc gave no %#zx bytes", n); return p; }
static void guest_free(void *p) { static void (*f)(void *); if (!f) f = guest_sym("free"); if (f) f(p); }

int a32_host_miss(a32_ctx *c, uint32_t pc) {
    uint64_t h = a32_proxy_host(pc);
    if (h == pc) return 0;
    const a32_bridge *ep = NULL;
    for (int i = 0, n = atomic_load_explicit(&g_nentry, memory_order_acquire); i < n; i++) if (g_entry[i].host == h) ep = &g_entry[i].plan;
    if (ep) {
        a32_ctx *prev = t_cur; t_cur = c;
        const char *why = a32_bridge_call(ep, c);
        t_cur = prev;
        if (why) { LOG("a32: host thread entry stopped: %s", why); return 0; }
        return 1;
    }
    pthread_once(&g_far_once, far_index);
    uint32_t j = (uint32_t)(h >> 2) & g_far_mask;
    while (g_far[j].host && g_far[j].host != h) j = (j + 1) & g_far_mask;
    far_t *f = &g_far[j];
    if (!f->host) { LOG("a32: the game called host address %#llx (its stand-in %#x), a function the bridge does not know", (unsigned long long)h, pc); return 0; }
    if (f->why) { LOG("a32: host call %s refused: %s", f->name, f->why); return 0; }
    if (first_call(&f->called)) LOG("a32: host call %s (%s → %c)", f->name, f->plan.guest, f->plan.ret);
    static _Atomic int traced;   /* the first calls with their arguments: a 32-bit game's graphics bring-up, readable from the log */
    if (atomic_load_explicit(&traced, memory_order_relaxed) < 400 && strcmp(f->name, "nvnDeviceGetProcAddress") && atomic_fetch_add(&traced, 1) < 400) LOG("a32:   %s(%#x, %#x, %#x, %#x)", f->name, c->r[0], c->r[1], c->r[2], c->r[3]);
    a32_ctx *prev = t_cur; t_cur = c;
    const char *why = a32_bridge_call(&f->plan, c);
    t_cur = prev;
    if (why) { LOG("a32: host call %s stopped: %s", f->name, why); return 0; }
    return 1;
}

/* thunk i: the guest function on the calling guest thread's stack (below its frame) and TLS; 8 word arguments (the extra are ignored), r0 back */
uint64_t a32_thunk_call(uint64_t i, const uint64_t *x) {
    a32_ctx *cur = t_cur;
    if (!cur) die("a32: the host called the game's %s from a thread that runs no guest code", g_thunk_name[i]);
    a32_ctx *c = malloc(sizeof *c);
    if (!c) die("a32: out of memory");
    *c = *cur;
    c->r[13] = (cur->r[13] - 0x100) & ~7u;
    uint32_t a[8];
    const char *why = a32_thunk_args(g_thunk_name[i], x, a);   /* a host pointer above 4 GB: its stand-in, never its low half */
    if (why) die("a32: the host called the game's %s with %s", g_thunk_name[i], why);
    a32_ctx *prev = t_cur; t_cur = c;
    int stop;
    uint32_t r = a32_call(&g_rt, c, g_thunk_fn[i], 8, a, &stop);
    t_cur = prev;
    if (stop != A32_STOP_RETURN) {
        a32_module *m = a32_module_of(&g_rt, c->next_pc);
        die("a32: the game's %s, called by the host, stopped %s at %s+%#x", g_thunk_name[i], a32_stop_name(stop), m ? m->name : "?",
            m ? c->next_pc - m->base : c->next_pc);
    }
    free(c);
    return r;
}

/* ---- the game's other threads (svc CreateThread / StartThread): their entries run through the a32 runtime ---- */
static void *low_stack(size_t size); static void *low_keep(size_t size);
static pthread_mutex_t g_tlr_mu = PTHREAD_MUTEX_INITIALIZER;
/* ExitThread ends in pthread_exit, which runs this: the thread's region, context and stack are free for the next thread */
static pthread_key_t g_end_key;
static void thread_end(void *p) {
    a32_ctx *c = p;
    pthread_mutex_lock(&g_tlr_mu); a32_os_tlr_free(&g_os, c->tpidruro); pthread_mutex_unlock(&g_tlr_mu);
    free(c); a32_stack_leave();
}
static void *thread_stack(size_t size) {
    void *p = a32_stack_new((uint32_t)size);
    if (!p) die("a32: no room below 4 GB for a thread's stack");
    return p;
}
static void thread_enter(uint64_t entry, uint64_t arg, uint64_t sp) {
    a32_ctx *c = calloc(1, sizeof *c);
    if (!c) die("a32: out of memory");
    pthread_mutex_lock(&g_tlr_mu); c->tpidruro = a32_os_tlr_new(&g_os); pthread_mutex_unlock(&g_tlr_mu);
    if (!c->tpidruro) die("a32: no thread local region left for a new thread");
    c->r[0] = (uint32_t)arg; c->r[13] = (uint32_t)sp & ~7u;
    c->fpscr = g_main.fpscr;
    pthread_setspecific(g_end_key, c);
    int stop = a32_run(&g_rt, c, (uint32_t)entry);   /* ExitThread ends the thread inside its svc: a return is a stop */
    a32_module *m = a32_module_of(&g_rt, c->next_pc);
    a32_module *lm = a32_module_of(&g_rt, c->r[14]);
    die("a32: a game thread (entry %#x) stopped %s at %s+%#x, lr %s+%#x, r0-r3 %#x %#x %#x %#x", (uint32_t)entry, a32_stop_name(stop), m ? m->name : "?",
        m ? c->next_pc - m->base : c->next_pc, lm ? lm->name : "?", lm ? c->r[14] - lm->base : c->r[14], c->r[0], c->r[1], c->r[2], c->r[3]);
}

int a32_host_bridge(a32_ctx *c, uint32_t i) {
    if (i >= (uint32_t)g_slots) return 0;
    slot_t *s = &g_slot[i];
    if (s->why) { LOG("a32: host call %s [%s] refused: %s", s->name32, s->name64, s->why); return 0; }
    if (first_call(&s->called)) LOG("a32: host call %s [%s] (%s → %c)", s->name32, s->name64, s->plan.guest, s->plan.ret);
    a32_ctx *prev = t_cur; t_cur = c;
    where_enter(s->name32, i, c->r[14], c->r[13]);
    const char *why = a32_bridge_call(&s->plan, c);
    where_leave();
    t_cur = prev;
    if (why) { LOG("a32: host call %s [%s] stopped: %s", s->name32, s->name64, why); return 0; }
    return 1;
}

int a32_pack_is(const char *dir) {
    char path[1024], line[256]; int yes = 0;
    if (snprintf(path, sizeof path, "%s/pack.tsv", dir) >= (int)sizeof path) return 0;
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    while (fgets(line, sizeof line, f)) if (!strncmp(line, "arch\ta32", 8)) yes = 1;
    fclose(f);
    return yes;
}

void a32_app_preload(const char *dir, const char **names, int n) {
    dm_set_module_dir(dir);   /* the pack: its shader library (vka_shader.c) and the rewriter's tables are read there */
    where_start();
    g_rt.bridge_lo = a32_mem_reserve(0x10000, 0x10000);
    if (!g_rt.bridge_lo) die("a32: no room below 4 GB for the bridge page");
    g_rt.bridge_hi = g_rt.bridge_lo + 0xFFF0; g_rt.stop_pc = g_rt.bridge_lo + 0xFFF0;
    uint32_t proxies = a32_mem_reserve(0x1000000, 0x10000);   /* stand-ins for host objects above 4 GB (a32_bridge.h), never accessible */
    if (!proxies || a32_proxy_init(proxies, 0x1000000)) die("a32: no room below 4 GB for the host objects' stand-ins");
    int joined = a32_mem_drop_sentinel();   // first: the heap takes the range on both sides of it (1,249 MB of it lay before the page on an AYN Thor, 325 MB behind it)
    static a32_gap gap[256]; int ng = a32_mem_gaps(gap, 256), los = 0;
    /* Less than the heap New Super Mario Bros. U Deluxe needs (more than 1,604 MB; Luigi's Mansion 2 HD more than 1,664 MB): the unused end of ART's large object space below it */
    if (ng && gap[0].hi - gap[0].lo < 0x74000000u && (los = a32_mem_take_los(0x10000000u))) ng = a32_mem_gaps(gap, 256);
    LOG("a32: a 32-bit game; free ranges below 4 GB of 16 MB or more%s%s:", joined ? " (Android's sentinel page at 0xebad6000 given back)" : "",
        los ? " (256 MB taken from the unused end of Android's large object space)" : "");
    for (int i = 0; i < ng; i++) if (gap[i].hi - gap[i].lo >= 0x1000000) LOG("a32:   %#x-%#x (%u MB)", gap[i].lo, gap[i].hi, (gap[i].hi - gap[i].lo) >> 20);
    int unresolved = a32_load(&g_rt, dir, names, n, bind, NULL);
    if (unresolved < 0) die("a32: the modules could not be loaded (above)");
    LOG("a32: %d modules loaded, %d host-replaced or missing names on the bridge page, %d unresolved", g_rt.n_mods, g_slots, unresolved);
    const char *rows = getenv("DM_OPTION_PATCHES");   /* the options switched on in Game settings (game.tsv option_patch) */
    for (int i = 0; rows && *rows && i < g_rt.n_mods; i++) if (!strcmp(g_rt.mods[i].name, "main")) {
        int k = a32_option_patch(&g_rt.mods[i], rows);
        if (k < 0) die("a32: option code patches failed their check (%d); none applied", k);
        LOG("a32: option code patches: %d for main build %s", k, g_rt.mods[i].build_id);
    }
    dm_fault_hook_register(fault_where);
    dm_fault_explain_register(crash_from_call);
    for (int i = 0; i < g_rt.n_mods; i++)   /* the SDK version (NVN's API version follows it) from the 32-bit sdk module */
        if (!strcmp(g_rt.mods[i].name, "sdk")) dm_sdk_image((const void *)(uintptr_t)g_rt.mods[i].base, g_rt.mods[i].size);
    guest_sym_fallback = sym_fallback;
    a32_bridge_set_fn_hook(callback_thunk);
    a32_bridge_set_thunk_guest(thunk_guest);
    guest_thread_enter_hook = thread_enter;
    if (pthread_key_create(&g_end_key, thread_end)) die("a32: no thread key left");
    guest_thread_stack_hook = thread_stack;
    guest_code_hook = in_translation; guest_context_hook = guest_context;
    for (int i = 0; i < g_rt.n_mods; i++) if (!strcmp(g_rt.mods[i].name, "main")) dm_guest_build = g_rt.mods[i].build_id;   /* crash reports, local play and the profile's rows go by it */
    dm_guest_ptr4 = 1; dm_guest_code = guest_code;
    extern void *(*dm_guest_low_alloc)(size_t), *(*dm_guest_low_map)(size_t); extern void (*dm_guest_low_free)(void *); extern void *(*dm_guest_entry_hook)(void (*)(void *));
    dm_guest_low_keep = low_keep; dm_guest_low_alloc = guest_malloc; dm_guest_low_map = low_stack; dm_guest_low_free = guest_free; dm_guest_entry_hook = guest_entry;
    /* The largest that fits, up to the 2 GB a 32-bit game's heap region has on a console: a game sizes its heaps by what GetInfo says it has (Pikmin 3 Deluxe asks 0x60900000
       + 0x3400000; Luigi's Mansion 2 HD all of it, and needs more than 1,664 MB for the clips of its guide) */
    uint32_t most = 0; ng = a32_mem_gaps(gap, 256);   /* to the last 2 MB: a game can need just a little more than a rounder number */
    for (int i = 0; i < ng; i++) { uint64_t lo = ((uint64_t)gap[i].lo + 0x1FFFFF) & ~0x1FFFFFull; if (gap[i].hi > lo && gap[i].hi - lo > most) most = (uint32_t)(gap[i].hi - lo) & ~0x1FFFFFu; }
    for (uint32_t heap = most < 0x80000000u ? most : 0x80000000u; heap >= 0x18000000u; heap -= 0x200000u)
        if (!a32_os_init(&g_os, &g_rt, heap, 0x8000000u, 0x4000000u)) return;
    die("a32: no room below 4 GB for the heap");
}

/* Memory below 4 GB for good, a guard below it: the main thread's stack and the movie decoders' input (the other threads' stacks: a32_stack_new). A stack lies there because
   host functions hand pointers to their locals to the game's functions (the audio renderer's parameter copy, hle_audren.c), which a 32-bit address reaches only there */
static void *low_stack(size_t size) {
    uint32_t lo = a32_mem_reserve((uint32_t)size + 0x10000u, 0x10000u);
    if (!lo || a32_mem_commit(lo + 0x10000u, (uint32_t)size, PROT_READ | PROT_WRITE)) die("a32: no room below 4 GB for a thread's stack");
    return (void *)(uintptr_t)(lo + 0x10000u);
}

/* dm_guest_low_keep: small things share a page, a font has pages of its own */
static void *low_keep(size_t size) {
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER; static uint32_t at, end;
    size = (size + 15) & ~(size_t)15;
    if (size >= 0x8000) return low_stack((size + 0xFFFF) & ~(size_t)0xFFFF);
    pthread_mutex_lock(&mu);
    if (end - at < size) { at = (uint32_t)(uintptr_t)low_stack(0x10000); end = at + 0x10000; }
    void *p = (void *)(uintptr_t)at; at += (uint32_t)size;
    pthread_mutex_unlock(&mu);
    return p;
}

static void guest_main_body(int argc, char **argv);
typedef struct { int argc; char **argv; } main_args;
static void *guest_main_thread(void *p) { main_args *a = p; guest_main_body(a->argc, a->argv); return NULL; }

void a32_app_guest_main(int argc, char **argv) {   /* on a thread of its own, its stack below 4 GB (low_stack) */
    enum { MAIN_STACK = 8 << 20 };
    main_args a = {argc, argv};
    pthread_attr_t at; pthread_attr_init(&at);
    pthread_attr_setstack(&at, low_stack(MAIN_STACK), MAIN_STACK);
    pthread_t th;
    if (pthread_create(&th, &at, guest_main_thread, &a)) die("a32: cannot start the game's main thread");
    pthread_attr_destroy(&at);
    pthread_join(th, NULL);
}

static void guest_main_body(int argc, char **argv) {
    void guest_thread_init(void); uint32_t svc_thread_main_init(void);
    guest_thread_init();
    uint32_t hmain = svc_thread_main_init();
    if (a32_main_thread(&g_os, &g_main, 0x100000, argc, (const char *const *)argv)) die("a32: no main thread");
    const char *step = "";
    int stop = a32_start(&g_os, &g_main, hmain, &step);
    a32_module *m = a32_module_of(&g_rt, g_main.r[14]);
    if (stop == A32_STOP_BRIDGE) {
        int i = (int)((g_main.next_pc - g_rt.bridge_lo) / 4);
        LOG("a32: the host call %s [%s] could not be made (above), during %s, from %s+%#x", g_slot[i].name32, g_slot[i].name64, step, m ? m->name : "?",
            m ? g_main.r[14] - m->base : g_main.r[14]);
        die("a32: a 32-bit game called a host function the bridge cannot call yet");
    }
    if (stop == A32_STOP_RETURN) { LOG("a32: nnMain returned"); return; }
    a32_module *pm = a32_module_of(&g_rt, g_main.next_pc);
    LOG("a32: stopped %s during %s at %#x (%s+%#x), lr %#x, exit arg %#x", a32_stop_name(stop), step, g_main.next_pc, pm ? pm->name : "?",
        pm ? g_main.next_pc - pm->base : 0, g_main.r[14], g_main.exit_arg);
    die("a32: the game stopped");
}
