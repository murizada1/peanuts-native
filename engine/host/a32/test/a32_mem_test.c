// Device test of the a32 guest regions below 4 GB (engine/host/a32/test/build.sh).
#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <unistd.h>
#include "../a32_mem.h"

#ifndef PR_SET_VMA
#define PR_SET_VMA 0x53564d41
#define PR_SET_VMA_ANON_NAME 0
#endif
static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

// ART's sentinel page cuts the space at 0xebad6000: one page nobody has access to is given back, anything else there stays
static void test_sentinel(void) {
    char *page = (char *)(uintptr_t)A32_ART_SENTINEL; a32_gap g[64]; int n, cut = 0;
    CHECK(a32_mem_drop_sentinel() == 0, "nothing mapped there: nothing to give back");
    CHECK(mmap(page, 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) == page, "map a page in use");
    strcpy(page, "mine");
    CHECK(a32_mem_drop_sentinel() == 0 && !strcmp(page, "mine"), "a page with access stays");
    munmap(page, 0x1000);
    CHECK(mmap(page, 0x2000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) == page, "map a larger reservation");
    CHECK(a32_mem_drop_sentinel() == 0, "a reservation of more than the one page stays");
    munmap(page, 0x2000);
    CHECK(mmap(page, 0x1000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) == page, "map the sentinel");
    n = a32_mem_gaps(g, 64);
    for (int i = 0; i < n; i++) cut += g[i].hi == A32_ART_SENTINEL;
    CHECK(cut == 1, "the page ends a free range");
    CHECK(a32_mem_drop_sentinel() == 1, "the sentinel is given back");
    n = a32_mem_gaps(g, 64); cut = 0;
    for (int i = 0; i < n; i++) cut += g[i].lo < A32_ART_SENTINEL && g[i].hi > A32_ART_SENTINEL + 0x1000;
    CHECK(cut == 1, "the ranges on both sides are one");
}

// The unused upper part of ART's large object space is taken only next to the largest free range, only under that name, only when nothing in it was ever touched
#define MB (1u << 20)
static char *los_map(uint32_t at, uint32_t size, const char *name) {
    char *p = mmap((void *)(uintptr_t)at, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    CHECK(p == (char *)(uintptr_t)at, "map the large object space");
    if (name) CHECK(!prctl(PR_SET_VMA, PR_SET_VMA_ANON_NAME, p, size, name), "name it");
    return p;
}
static void test_los(void) {
    const char *name = "dalvik-free list large object space"; a32_gap g[64];
    a32_mem_gaps(g, 64);
    uint32_t lo = (g[0].lo + 0x1FFFFF) & ~0x1FFFFFu, hi = lo + 512 * MB;
    if (lo > g[0].lo) CHECK(mmap((void *)(uintptr_t)g[0].lo, lo - g[0].lo, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) != MAP_FAILED, "fill up to it");
    CHECK(a32_mem_take_los(256 * MB) == 0, "no such space: nothing taken");
    char *p = los_map(lo, 512 * MB, NULL);
    CHECK(a32_mem_take_los(256 * MB) == 0, "a mapping without the name stays");
    munmap(p, 512 * MB); p = los_map(lo, 512 * MB, name);
    strcpy(p, "low"); p[300 * MB] = 1;
    CHECK(a32_mem_take_los(256 * MB) == 0 && p[300 * MB] == 1, "a page in use in that part: all of it stays");
    munmap(p, 512 * MB); p = los_map(lo, 512 * MB, name); strcpy(p, "low");
    CHECK(a32_mem_take_los(300 * MB) == 0, "ART keeps at least half");
    void *wall = mmap((void *)(uintptr_t)hi, 0x1000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    CHECK(a32_mem_take_los(256 * MB) == 0, "not next to the largest free range: stays");
    munmap(wall, 0x1000);
    CHECK(a32_mem_take_los(256 * MB) == 1 && !strcmp(p, "low"), "the unused upper part is taken, the rest stays");
    a32_mem_gaps(g, 64);
    CHECK(g[0].lo == hi - 256 * MB, "the largest free range starts 256 MB lower: %#x", g[0].lo);
    munmap(p, 256 * MB);
}

// A thread that has ended leaves its stack to a later one; two threads alive never share one
static pthread_barrier_t g_all_in;
static void *on_stack(void *p) {
    volatile char *mine = __builtin_alloca(4096); char v = (char)(uintptr_t)p;
    memset((void *)mine, v, 4096);
    if (p) pthread_barrier_wait(&g_all_in);
    for (int i = 0; i < 4096; i++) if (mine[i] != v) { __atomic_fetch_add(&fails, 1, __ATOMIC_RELAXED); break; }
    a32_stack_leave(); return NULL;
}
static void *spawn(pthread_t *t, void *arg) {   // detached with arg NULL, as the game's threads are
    void *st = a32_stack_new(1 << 20); pthread_attr_t a; pthread_attr_init(&a);
    CHECK(st && (uintptr_t)st + (1 << 20) <= 0x100000000ull, "a stack below 4 GB: %p", st);
    CHECK(!((char *)st)[(1 << 20) - 64], "a stack given out again is clean");
    pthread_attr_setstack(&a, st, 1 << 20); if (!arg) pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    CHECK(!pthread_create(t, &a, on_stack, arg), "make a thread"); pthread_attr_destroy(&a); return st;
}
static void test_stacks(void) {
    enum { N = 8 }; pthread_t t[N]; void *st[N], *seen[600]; int n = 0;
    for (int i = 0; i < 600; i++) {
        void *s = spawn(t, NULL); int k = 0; while (k < n && seen[k] != s) k++;
        if (k == n) seen[n++] = s;
        usleep(200);
    }
    CHECK(n < 60, "600 threads one after another took %d stacks", n);
    pthread_barrier_init(&g_all_in, NULL, N);
    for (int i = 0; i < N; i++) { st[i] = spawn(&t[i], (void *)(uintptr_t)(i + 1)); for (int k = 0; k < i; k++) CHECK(st[k] != st[i], "two threads alive on one stack"); }
    for (int i = 0; i < N; i++) pthread_join(t[i], NULL);
    printf("600 threads one after another used %d stacks\n", n);
}

int main(void) {
    test_sentinel();
    test_los();
    test_stacks();
    a32_gap g[64];
    int n = a32_mem_gaps(g, 64);
    CHECK(n > 0, "no free range below 4 GB");
    for (int i = 0; i < n; i++) {
        CHECK(g[i].hi > g[i].lo && (uint64_t)g[i].hi <= 0x100000000ull && g[i].lo >= A32_MEM_FLOOR, "gap %d %#x-%#x", i, g[i].lo, g[i].hi);
        if (i) CHECK(g[i].hi - g[i].lo <= g[i - 1].hi - g[i - 1].lo, "gaps not largest first at %d", i);
    }
    printf("largest free range below 4 GB: %#x-%#x (%u MB), %d ranges\n", g[0].lo, g[0].hi, (g[0].hi - g[0].lo) >> 20, n);

    // something already mapped where the first reservation would go is left alone
    uint32_t first = (g[0].lo + 0x1FFFFF) & ~0x1FFFFFu;
    char *pre = mmap((void *)(uintptr_t)first, 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    CHECK(pre == (void *)(uintptr_t)first, "pre-map");
    strcpy(pre, "mine");

    uint32_t a = a32_mem_reserve(64u << 20, 0x200000), b = a32_mem_reserve(64u << 20, 0x200000);
    CHECK(a && b && a != b, "reserve: %#x %#x", a, b);
    CHECK(a % 0x200000 == 0 && b % 0x200000 == 0, "alignment %#x %#x", a, b);
    CHECK(!(a < first + 0x10000 && first < a + (64u << 20)) && !(b < first + 0x10000 && first < b + (64u << 20)), "overlaps the pre-map");
    CHECK(!(a < b + (64u << 20) && b < a + (64u << 20)), "the two reservations overlap");
    CHECK(strcmp(pre, "mine") == 0, "pre-map clobbered");

    CHECK(a32_mem_commit(a + 0x1000, 0x2000, PROT_READ | PROT_WRITE) == 0, "commit");
    volatile uint32_t *p = (uint32_t *)(uintptr_t)(a + 0x1000);
    p[0] = 0x12345678; p[0x7FF] = 0x9ABCDEF0;
    CHECK(p[0] == 0x12345678 && p[0x7FF] == 0x9ABCDEF0, "committed memory");
    n = a32_mem_gaps(g, 64);
    CHECK(a32_mem_reserve(g[0].hi - g[0].lo + 0x400000, 0x200000) == 0, "a reservation larger than every free range must fail");

    // a reservation takes the smallest range it fits in: the largest stays whole for the heap
    n = a32_mem_gaps(g, 64);
    uint32_t split = (g[0].lo + (96u << 20) + 0x1FFFFF) & ~0x1FFFFFu;   // cuts about 96 MB off the largest range
    CHECK(mmap((void *)(uintptr_t)split, 0x1000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) == (void *)(uintptr_t)split, "split");
    a32_gap cut = {g[0].lo, split};
    n = a32_mem_gaps(g, 64); a32_gap large = g[0];
    uint32_t c = a32_mem_reserve(80u << 20, 0x200000);
    CHECK(c && !(c >= large.lo && c < large.hi) && (c >= cut.lo && c < cut.hi), "80 MB at %#x: want it in %#x-%#x, not in the largest range %#x-%#x", c, cut.lo, cut.hi, large.lo, large.hi);

    printf(fails ? "FAIL (%d)\n" : "PASS\n", fails);
    return fails != 0;
}
