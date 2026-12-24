/* See a32_os.h. */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#undef R_OK   /* access()'s */
#include <time.h>
#include "a32_os.h"
#include "a32_svcabi.h"

enum { MS_FREE = 0, MS_CODE = 3, MS_NORMAL = 5, MS_ALIAS = 7, MS_STACK = 0xB, MS_THREAD_LOCAL = 0xC };
enum { PERM_NONE = 0, PERM_RW = 3, PERM_RX = 5 };
enum { R_OK = 0, R_INVALID_SIZE = 0xCA01, R_INVALID_ADDRESS = 0xCC01, R_INVALID_STATE = 0xD401, R_OUT_OF_MEMORY = 0xD001,
       R_INVALID_ENUM = 0xF001 };
enum { TLR_POOL = 0x100000, TLR_SIZE = 0x200 };

int a32_os_init(a32_os *os, a32_rt *rt, uint32_t heap_max, uint32_t stack_size, uint32_t alias_size) {
    memset(os, 0, sizeof *os);
    os->rt = rt;
    os->heap_max = heap_max; os->stack_size = stack_size; os->alias_size = alias_size;
    if (!(os->heap_lo = a32_mem_reserve(heap_max, 0x200000))) return -1;
    os->stack_lo = a32_mem_reserve(stack_size, 0x200000);
    if (!os->stack_lo || !(os->alias_lo = a32_mem_reserve(alias_size, 0x200000))) {   /* given back: the caller tries a smaller heap */
        munmap((void *)(uintptr_t)os->heap_lo, heap_max); if (os->stack_lo) munmap((void *)(uintptr_t)os->stack_lo, stack_size);
        return -1;
    }
    if (!(os->tlr_lo = a32_mem_reserve(TLR_POOL, 0x10000)) || a32_mem_commit(os->tlr_lo, TLR_POOL, PROT_READ | PROT_WRITE)) return -1;
    os->tlr_next = os->tlr_lo; os->tlr_end = os->tlr_lo + TLR_POOL;
    a32_host_log("a32: heap %#x+%#x, stack region %#x+%#x, alias %#x+%#x", os->heap_lo, heap_max, os->stack_lo, stack_size, os->alias_lo, alias_size);
    return 0;
}

uint32_t a32_os_tlr_new(a32_os *os) {
    uint32_t t = os->tlr_free;
    if (t) os->tlr_free = *(uint32_t *)(uintptr_t)t;
    else if (os->tlr_next + TLR_SIZE > os->tlr_end) return 0;
    else { t = os->tlr_next; os->tlr_next += TLR_SIZE; }
    memset((void *)(uintptr_t)t, 0, TLR_SIZE);
    return t;
}

void a32_os_tlr_free(a32_os *os, uint32_t tlr) { *(uint32_t *)(uintptr_t)tlr = os->tlr_free; os->tlr_free = tlr; }

typedef struct { uint64_t addr, size; uint32_t state, attr, perm, ipc, dev, pad; } memory_info;

/* the range holding a and what it is: modules, heap, MapMemory'd stacks, alias, TLRs; Free between them */
static void query(a32_os *os, uint32_t a, memory_info *mi) {
    struct { uint32_t lo, size, state, perm; } k[8 + 256 + 64];
    int n = 0;
    for (int i = 0; i < os->rt->n_mods && n < 64; i++) k[n++] = (typeof(k[0])){os->rt->mods[i].base, os->rt->mods[i].size, MS_CODE, PERM_RX};
    if (os->heap_size) k[n++] = (typeof(k[0])){os->heap_lo, os->heap_size, MS_NORMAL, PERM_RW};
    k[n++] = (typeof(k[0])){os->tlr_lo, os->tlr_end - os->tlr_lo, MS_THREAD_LOCAL, PERM_RW};
    for (uint32_t i = 0; i < os->mapped_n; i++) k[n++] = (typeof(k[0])){os->mapped[i].dst, os->mapped[i].size, MS_STACK, PERM_RW};
    memset(mi, 0, sizeof *mi);
    uint64_t free_lo = 0, free_hi = 0x100000000ull;
    for (int i = 0; i < n; i++) {
        if (a - k[i].lo < k[i].size) { mi->addr = k[i].lo; mi->size = k[i].size; mi->state = k[i].state; mi->perm = k[i].perm; return; }
        uint64_t lo = k[i].lo, hi = (uint64_t)k[i].lo + k[i].size;
        if (hi <= a && hi > free_lo) free_lo = hi;
        if (lo > a && lo < free_hi) free_hi = lo;
    }
    mi->addr = free_lo; mi->size = free_hi - free_lo; mi->state = MS_FREE; mi->perm = PERM_NONE;
}

/* GetInfo ids the OS layer answers (address-space layout); the rest go to the host */
static int get_info(a32_os *os, uint32_t id, uint64_t *v) {
    uint64_t used = os->heap_size;
    for (int i = 0; i < os->rt->n_mods; i++) used += os->rt->mods[i].size;
    switch (id) {
    case 2: *v = os->alias_lo; return 1;       case 3: *v = os->alias_size; return 1;
    case 4: *v = os->heap_lo; return 1;        case 5: *v = os->heap_max; return 1;
    case 6: *v = (uint64_t)os->heap_max + used - os->heap_size; return 1;
    case 7: *v = used; return 1;
    case 0x15: *v = (uint64_t)os->heap_max + used - os->heap_size; return 1;   /* Total/UsedNonSystemMemorySize: the same budget as 6 / 7 */
    case 0x16: *v = used; return 1;
    case 12: *v = 0x200000; return 1;          case 13: *v = 0xFFE00000u; return 1;   /* AslrRegion: the 32-bit space */
    case 14: *v = os->stack_lo; return 1;      case 15: *v = os->stack_size; return 1;
    default: return 0;
    }
}

/* Horizon's pages are 4 KB; a phone's may be 16 KB (Android 15 allows it). A range that is not whole pages of the phone's is opened up to their edges and copied:
   what lies beside it in the region is no one's, or another range already open */
static uint32_t page_now;   /* that size, once asked for */
static uint32_t page_mask(void) { if (!page_now) page_now = (uint32_t)sysconf(_SC_PAGESIZE); return page_now - 1; }

static int memory_svc(a32_os *os, a32_ctx *c, uint32_t num) {
    uint32_t *r = c->r;
    switch (num) {
    case 0x01:   /* SetHeapSize(size) -> r1 heap address */
        if (r[1] % 0x200000) { r[0] = R_INVALID_SIZE; return 1; }
        if (r[1] > os->heap_max) { r[0] = R_OUT_OF_MEMORY; return 1; }
        if (r[1] > os->heap_size && a32_mem_commit(os->heap_lo + os->heap_size, r[1] - os->heap_size, PROT_READ | PROT_WRITE)) { r[0] = R_OUT_OF_MEMORY; return 1; }
        if (r[1] < os->heap_size) {   /* shrinking: the memory goes back, zero when given again */
            void *at = (void *)(uintptr_t)(os->heap_lo + r[1]);
            mmap(at, os->heap_size - r[1], PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
        }
        os->heap_size = r[1]; r[0] = R_OK; r[1] = os->heap_lo; return 1;
    case 0x02: case 0x03:   /* SetMemoryPermission / SetMemoryAttribute: accepted, not enforced */
        r[0] = R_OK; return 1;
    case 0x04: {   /* MapMemory(dst, src, size): the SDK moves a thread's stack from the heap into the stack region */
        uint32_t dst = r[0], src = r[1], size = r[2];
        if (!size || (dst | src | size) & 0xFFF) { r[0] = R_INVALID_SIZE; return 1; }
        if (dst - os->stack_lo >= os->stack_size || size > os->stack_lo + os->stack_size - dst) { r[0] = R_INVALID_ADDRESS; return 1; }
        if (os->mapped_n == sizeof os->mapped / sizeof *os->mapped) { r[0] = R_OUT_OF_MEMORY; return 1; }
        uint32_t pg = page_mask();
        if ((dst | src | size) & pg) {
            uint32_t lo = dst & ~pg, hi = (dst + size + pg) & ~pg;
            if (mprotect((void *)(uintptr_t)lo, hi - lo, PROT_READ | PROT_WRITE)) { r[0] = R_OUT_OF_MEMORY; return 1; }
            memcpy((void *)(uintptr_t)dst, (void *)(uintptr_t)src, size);
            os->mapped[os->mapped_n].dst = dst; os->mapped[os->mapped_n].src = src; os->mapped[os->mapped_n].size = size; os->mapped_n++;
            r[0] = R_OK; return 1;
        }
        void *p = mremap((void *)(uintptr_t)src, size, size, MREMAP_MAYMOVE | MREMAP_FIXED | MREMAP_DONTUNMAP, (void *)(uintptr_t)dst);
        if (p != (void *)(uintptr_t)dst) {   /* no DONTUNMAP, or a source of several mappings (heap that was a stack before): copied into fresh memory. A failed mremap has unmapped dst already */
            if (mmap((void *)(uintptr_t)dst, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED) { r[0] = R_OUT_OF_MEMORY; return 1; }
            memcpy((void *)(uintptr_t)dst, (void *)(uintptr_t)src, size);
        }
        mprotect((void *)(uintptr_t)src, size, PROT_NONE);
        os->mapped[os->mapped_n].dst = dst; os->mapped[os->mapped_n].src = src; os->mapped[os->mapped_n].size = size; os->mapped_n++;
        r[0] = R_OK; return 1;
    }
    case 0x05: {   /* UnmapMemory(dst, src, size): the contents go back to the source */
        uint32_t dst = r[0], src = r[1], size = r[2];
        for (uint32_t i = 0; i < os->mapped_n; i++) {
            if (os->mapped[i].dst != dst || os->mapped[i].src != src || os->mapped[i].size != size) continue;
            int whole = !((dst | src | size) & page_mask());   /* else the pages are shared with their neighbours: they stay open */
            if (whole) mprotect((void *)(uintptr_t)src, size, PROT_READ | PROT_WRITE);
            memcpy((void *)(uintptr_t)src, (void *)(uintptr_t)dst, size);
            if (whole) mmap((void *)(uintptr_t)dst, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
            os->mapped[i] = os->mapped[--os->mapped_n];
            r[0] = R_OK; return 1;
        }
        r[0] = R_INVALID_STATE; return 1;
    }
    case 0x06: {   /* QueryMemory(MemoryInfo *, -, addr) -> r1 PageInfo */
        memory_info mi;
        query(os, r[2], &mi);
        memcpy((void *)(uintptr_t)r[0], &mi, sizeof mi);
        r[0] = R_OK; r[1] = 0; return 1;
    }
    case 0x29: {   /* GetInfo: the address-space ids here, the rest delegated */
        uint64_t v;
        if (!get_info(os, r[1], &v)) return 0;
        r[0] = R_OK; r[1] = (uint32_t)v; r[2] = (uint32_t)(v >> 32); return 1;
    }
    }
    return 0;
}

static const a32_svc_abi *abi_of(uint32_t num) {
    for (size_t i = 0; i < sizeof a32_svc_abi_table / sizeof *a32_svc_abi_table; i++)
        if (a32_svc_abi_table[i].num == num) return &a32_svc_abi_table[i];
    return NULL;
}

static int svc_inner(a32_os *os, a32_ctx *c, uint32_t num);

/* the first 64 svcs that fail, and every SetHeapSize, to the log: how a game's startup went */
int a32_os_svc(a32_os *os, a32_ctx *c, uint32_t num) {
    static _Atomic int failed;
    uint32_t in[4] = {c->r[0], c->r[1], c->r[2], c->r[3]};
    int done = svc_inner(os, c, num);
    static _Atomic int infos;
    if (done && num == 0x29 && atomic_fetch_add(&infos, 1) < 32)
        a32_host_log("a32: GetInfo(%#x, %#x, %#x) = %#x, %#x:%#x", in[1], in[2], in[3], c->r[0], c->r[2], c->r[1]);
    if (done && num == 0x01) a32_host_log("a32: SetHeapSize(%#x) = %#x, heap %#x", in[1], c->r[0], c->r[1]);
    else if (done && c->r[0] && num && !strchr("\x07\x0A\x0B\x17\x18\x1C\x1E\x26", (int)num) && atomic_fetch_add(&failed, 1) < 64)   /* waits time out and a reset finds nothing signalled routinely; sleep, the tick, the exits and Break give no result in r0 */
        a32_host_log("a32: svc %#x(%#x, %#x, %#x, %#x) = %#x", num, in[0], in[1], in[2], in[3], c->r[0]);
    return done;
}

static int svc_inner(a32_os *os, a32_ctx *c, uint32_t num) {
    static pthread_mutex_t mem = PTHREAD_MUTEX_INITIALIZER;   /* the list of stacks and the heap's size: threads make and end threads at once */
    pthread_mutex_lock(&mem); int served = memory_svc(os, c, num); pthread_mutex_unlock(&mem);
    if (served) return 1;
    const a32_svc_abi *a = abi_of(num);
    if (!a) return 0;
    uint64_t regs[8] = {0};
    for (int i = 0; i < 8; i++) {
        if (a->in_lo[i] >= 0) regs[i] = c->r[a->in_lo[i]];
        if (a->in_hi[i] >= 0) regs[i] |= (uint64_t)c->r[a->in_hi[i]] << 32;
    }
    if (!a32_host_svc64(num, regs)) return 0;
    for (int i = 0; i < 8; i++) {
        if (a->out_lo[i] >= 0) c->r[a->out_lo[i]] = (uint32_t)regs[i];
        if (a->out_hi[i] >= 0) c->r[a->out_hi[i]] = (uint32_t)(regs[i] >> 32);
    }
    return 1;
}

#ifndef __aarch64__
static uint64_t ticks(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 19200000u + (uint64_t)t.tv_nsec * 12 / 625; }   /* a PC, for its tests */
#else
static uint64_t ticks(void) {   /* Horizon's 19.2 MHz system tick from the host's counter */
    uint64_t v, f;
    __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(v));
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
    if (!f || f == 19200000) return v;
    return (uint64_t)((unsigned __int128)v * 19200000u / f);
}
#endif

int a32_os_undef(a32_os *os, a32_ctx *c, uint32_t word) {
    (void)os;
    /* mrrc p15, #0|#1, rt, rt2, c14: CNTPCT / CNTVCT */
    if ((word & 0x0FF00FEF) == 0x0C500F0E && (word >> 28) == 0xE) {
        uint32_t rt = (word >> 12) & 15, rt2 = (word >> 16) & 15;
        if (rt == 15 || rt2 == 15 || rt == rt2) return 0;
        uint64_t t = ticks();
        c->r[rt] = (uint32_t)t; c->r[rt2] = (uint32_t)(t >> 32);
        c->next_pc += 4;
        return 1;
    }
    return 0;
}
