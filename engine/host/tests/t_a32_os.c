// The memory a 32-bit process gets (a32/a32_os.c, a32_mem.c) on a PC: the heap, thread stacks moved into the stack region and back on a phone with 4 KB pages and on one with 16 KB,
// and the stacks and thread regions of ended threads given to the next ones. The runtime itself needs an ARM64 phone (a32/test/build.sh)
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
static long page = 4096;
static long my_sysconf(int name) { return name == _SC_PAGESIZE ? page : sysconf(name); }
#define sysconf my_sysconf
#include "a32/a32_os.c"
#undef sysconf
#include "a32/a32_mem.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
void a32_host_log(const char *fmt, ...) { (void)fmt; }
static uint32_t asked;
int a32_host_svc64(uint32_t num, uint64_t *x) { asked = num; x[0] = 0; x[1] = 0x77; return 1; }

static a32_os os; static a32_rt rt; static a32_ctx c;
static uint32_t svc(uint32_t num, uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3) { c.r[0] = r0; c.r[1] = r1; c.r[2] = r2; c.r[3] = r3; CHECK(a32_os_svc(&os, &c, num), "svc %#x is served", num); return c.r[0]; }
static char *at(uint32_t a) { return (char *)(uintptr_t)a; }

static void stacks(long pg, uint32_t dst, uint32_t src, uint32_t size) {
    page = pg;
    memset(at(src), 0x5A, size); at(src)[-1] = 1; at(src)[size] = 2;
    CHECK(!svc(0x04, dst, src, size, 0), "%ld: MapMemory %#x <- %#x +%#x", pg, dst, src, size);
    CHECK(at(dst)[0] == 0x5A && at(dst)[size - 1] == 0x5A, "%ld: the contents move along", pg);
    memset(at(dst), 0x33, size);
    CHECK(svc(0x05, dst, src + 0x1000, size, 0), "%ld: UnmapMemory of another source is refused", pg);
    CHECK(!svc(0x05, dst, src, size, 0), "%ld: UnmapMemory", pg);
    CHECK(at(src)[0] == 0x33 && at(src)[size - 1] == 0x33 && at(src)[-1] == 1 && at(src)[size] == 2, "%ld: and back, the heap beside it untouched", pg);
}
static void *leaves(void *p) { (void)p; volatile char deep[4096]; memset((void *)deep, 1, sizeof deep); a32_stack_leave(); return NULL; }

int main(void) {
    CHECK(!a32_os_init(&os, &rt, 0x10000000, 0x2000000, 0x1000000), "256 MB of heap, 32 MB of stacks");
    CHECK(!svc(0x01, 0, 0x4000000, 0, 0) && c.r[1] == os.heap_lo, "SetHeapSize(64 MB)");
    CHECK(svc(0x01, 0, 0x20000000, 0, 0) && svc(0x01, 0, 0x4000001, 0, 0), "more than there is, or no multiple of 2 MB: refused");
    at(os.heap_lo)[0x3FFFFFF] = 1;
    stacks(4096, os.stack_lo + 0x11000, os.heap_lo + 0x23000, 0x5000);
    page_now = 0;   // read again: a phone with 16 KB pages, on whose edges neither range lies
    stacks(16384, os.stack_lo + 0x31000, os.heap_lo + 0x53000, 0x5000);
    stacks(16384, os.stack_lo + 0x40000, os.heap_lo + 0x80000, 0x8000);   // and one that does

    void *seen = NULL; int kinds = 0;
    for (int i = 0; i < 100; i++) {
        void *s = a32_stack_new(1 << 20); pthread_t t; pthread_attr_t a; pthread_attr_init(&a);
        CHECK(s && (uintptr_t)s + (1 << 20) <= 1ull << 32, "a stack below 4 GB");
        if (s != seen) { seen = s; kinds++; }
        pthread_attr_setstack(&a, s, 1 << 20); CHECK(!pthread_create(&t, &a, leaves, NULL), "a thread on it"); pthread_join(t, NULL); usleep(100);
    }
    CHECK(kinds < 20, "100 threads one after another used %d stacks", kinds);
    uint32_t first = a32_os_tlr_new(&os); memset(at(first), 9, 0x200); a32_os_tlr_free(&os, first);
    CHECK(a32_os_tlr_new(&os) == first && !at(first)[0x1FF], "a thread region comes back clean");
    CHECK(!svc(0x25, 0, 5, 0, 0) && asked == 0x25 && c.r[1] == 0x77, "any other svc goes to the host by the AArch32 convention");
    printf(fails ? "t_a32_os: %d FAILED\n" : "t_a32_os: ok\n", fails); return fails != 0;
}
