// Device test of the 32-bit bridge (a32_bridge.c): the guest's parameters read from its 32-bit names, and calls of 64-bit host functions with the guest's
// registers and stack placed as AAPCS64 wants them (engine/host/a32/test/build.sh).
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include "../a32_bridge.h"
#include "../a32_mem.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
void a32_host_log(const char *fmt, ...) { va_list a; va_start(a, fmt); vprintf(fmt, a); va_end(a); printf("\n"); }

static void params(const char *name, int want_n, const char *want) {
    char k[32] = "";
    int n = a32_guest_params(name, k, sizeof k);
    CHECK(n == want_n && (n < 0 || !strcmp(k, want)), "%s: %d \"%s\", want %d \"%s\"", name, n, k, want_n, want);
}

static uint64_t got[8]; static double gotd[3];
static uint32_t h1(uint64_t *out, uint32_t h, int64_t off, void *buf, uint64_t n) {
    got[0] = (uint64_t)(uintptr_t)out; got[1] = h; got[2] = (uint64_t)off; got[3] = (uint64_t)(uintptr_t)buf; got[4] = n; got[5] = *out;
    *out = 0x100000005ull; return 7;
}
static void h2(void *self, uint32_t v) { got[0] = (uint64_t)(uintptr_t)self; got[1] = v; }
static uint64_t h3(uint32_t a, uint64_t b) { return b + a; }
static double h4(float a, double b, float c) { gotd[0] = a; gotd[1] = b; gotd[2] = c; return a + b + c; }
static uint32_t h5(uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e, void *f) {
    got[0] = (uint64_t)(uintptr_t)f; return a + b + c + d + e;
}
static void *g_put;
static void h6(void **pp) { *pp = g_put; }
static void *h7(void) { return g_put; }
static int64_t h8(int32_t a, int64_t b) { return (int64_t)a + b; }
static void h9(void *p) { got[0] = (uint64_t)(uintptr_t)p; }
static void h10(void **pp) { got[1] = (uint64_t)(uintptr_t)*pp; }
static uint32_t hOpen(uint64_t *out, const char *path, int mode) { (void)path; (void)mode; got[2] = *out; *out = 0x400000000000150ull; return 0; }
static uint32_t hSize(int64_t *out, uint64_t h) { got[3] = h; *out = 0x1234; return 0; }
static uint64_t hS(void *p, int n, const uint64_t *sd) { (void)p; for (int i = 0; i < 2 * n && i < 4; i++) got[i] = sd[i]; return 1; }
static uint8_t gotm[0x50 * 40];
static uint64_t hM(void *p, int n, const void *rq) { (void)p; memcpy(gotm, rq, (size_t)n * 0x28); return 1; }
static uint64_t hE(void *p, int n, const uint64_t *sd) { (void)p; for (int i = 0; i < 3 * n && i < 6; i++) got[i] = sd[i]; return 1; }
static void hCloseAR(void *obj, void *state) { got[2] = (uint64_t)(uintptr_t)obj; got[3] = (uint64_t)(uintptr_t)state; }
static uint64_t hb(void) { return 0xFFFFFF01u; }   /* a bool whose upper bits AAPCS64 leaves undefined */
static void hA(void *self, int n, void *const *p) { got[0] = (uint64_t)(uintptr_t)self; got[1] = (uint64_t)n; got[2] = 0; if (p) for (int i = 0; i < n && i < 4; i++) got[2 + i] = (uint64_t)(uintptr_t)p[i]; }
static void hF(void (*cb)(void), void *p) { got[0] = (uint64_t)(uintptr_t)cb; got[1] = (uint64_t)(uintptr_t)p; }
static void *fn_hook(uint32_t guest_fn) { return (void *)(uintptr_t)(0x900000000ull + guest_fn); }   /* the app gives a thunk */
static uint32_t thunk_guest(int i) { return 0x55000u + (uint32_t)i; }   /* the app's: the guest function thunk i runs */
static uint64_t thunk_seen[9];
uint64_t a32_thunk_call(uint64_t i, const uint64_t *x) {   /* the thunks' C side: here a record of what arrived */
    thunk_seen[0] = i; memcpy(thunk_seen + 1, x, 8 * sizeof *x); return 0xABCD0000u + i;
}

static float sf(const a32_ctx *c, int i) { uint32_t b = (uint32_t)(c->d[i / 2] >> (32 * (i & 1))); float f; memcpy(&f, &b, 4); return f; }
static void set_sf(a32_ctx *c, int i, float f) { uint32_t b; memcpy(&b, &f, 4); int s = 32 * (i & 1); c->d[i / 2] = (c->d[i / 2] & ~(0xFFFFFFFFull << s)) | (uint64_t)b << s; }
static void set_df(a32_ctx *c, int i, double f) { memcpy(&c->d[i], &f, 8); }

static void *proxy_thread(void *out) {
    uint32_t *got = out; intptr_t bad = 0;
    for (int r = 0; r < 20; r++) for (uint32_t i = 0; i < 1000; i++) {
        uint64_t h = 0x5500000000ull + 0x40ull * i;
        if (!a32_proxy_guest(h, &got[i]) || a32_proxy_host(got[i]) != h) bad++;
    }
    return (void *)bad;
}

int main(void) {
    // ---- the guest's parameters, read from its 32-bit names ----
    params("_ZN2nn2fs8ReadFileEPjNS0_10FileHandleExPvj", 5, "nhxpw");
    params("nndiagStartup", -2, "");
    params("_ZN2nn2oe16GetOperationModeEv", 0, "");
    params("_ZN2nn7account13ListOpenUsersEPiPNS0_3UidEi", 3, "npW");
    params("_Z1fPPvPyfd", 4, "opfd");
    params("_Z1gIiEvi", 1, "W");
    params("_ZNK2nn3hid9NpadState3GetEv", 0, "");
    params("_ZN2nn3hid22SetSupportedNpadIdTypeEPKjj", 2, "nw");
    params("_ZN2nn5audio24GetInputStreamStatisticsEPNS0_15InputStreamTypeEb", 2, "pw");
    params("_ZN2nn2fs9CloseFileENS0_10FileHandleE", 1, "h");
    params("_ZN2nn2fs12SetAllocatorEPFPvjEPFvS1_jE", 2, "pp");
    params("_Z1hPKcz", 2, "p.");
    params("_ZN2nn2os11SetHostArgvEPPc", 1, "o");
    params("_ZN2nn4time19ToCalendarTimeInUtcEPNS0_12CalendarTimeEPNS0_22CalendarAdditionalInfoERKNS0_9PosixTimeE", 3, "ppp");
    params("_ZN2nn3err14ShowErrorEndOfEPKNS_6ResultEPKcS5_", 3, "ppp");
    params("_ZN2nn2fs8MountRomEPKcPvjl", 4, "ppwW");

    // ---- calls ----
    uint32_t g = a32_mem_reserve(0x20000, 0x10000);
    CHECK(g && !a32_mem_commit(g, 0x20000, PROT_READ | PROT_WRITE), "guest memory");
    uint32_t *gw = (uint32_t *)(uintptr_t)g;
    static a32_ctx c; a32_bridge b;
    const char *why;

    // size_t * out (shadowed: the host's 8 bytes reach the guest as 4, the next word kept), int64 in r2:r3, the rest on the stack
    why = a32_bridge_plan(&b, "_Z2h1PjjxPvj", "w", "qwxpz", (void *)h1);
    CHECK(!why, "plan h1: %s", why ? why : "");
    memset(&c, 0, sizeof c);
    gw[0] = 3; gw[1] = 0xAAAAAAAA;
    c.r[0] = g; c.r[1] = 0x11; c.r[2] = 0x89ABCDEF; c.r[3] = 0x01234567; c.r[13] = g + 0x1000; c.r[14] = 0x5554;
    gw[0x1000 / 4] = g + 0x100; gw[0x1000 / 4 + 1] = 0x40;
    why = a32_bridge_call(&b, &c);
    CHECK(!why, "call h1: %s", why ? why : "");
    CHECK(got[0] != g && got[1] == 0x11 && got[2] == 0x0123456789ABCDEFull && got[3] == g + 0x100 && got[4] == 0x40 && got[5] == 3,
          "h1 args %#llx %#llx %#llx %#llx %#llx in %llu", (unsigned long long)got[0], (unsigned long long)got[1], (unsigned long long)got[2],
          (unsigned long long)got[3], (unsigned long long)got[4], (unsigned long long)got[5]);
    CHECK(gw[0] == 5 && gw[1] == 0xAAAAAAAA && c.r[0] == 7 && c.next_pc == 0x5554, "h1 out %u next %#x r0 %u pc %#x", gw[0], gw[1], c.r[0], c.next_pc);

    // a member function: the host's first parameter is this
    CHECK(!a32_bridge_plan(&b, "_ZN1A1fEj", "v", "pw", (void *)h2), "plan h2");
    memset(&c, 0, sizeof c); c.r[0] = g + 8; c.r[1] = 99; c.r[13] = g + 0x1000;
    CHECK(!a32_bridge_call(&b, &c) && got[0] == g + 8 && got[1] == 99, "h2 %#llx %llu", (unsigned long long)got[0], (unsigned long long)got[1]);

    // a 64-bit argument after one word skips r1 (r2:r3); a 64-bit result in r0:r1
    CHECK(!a32_bridge_plan(&b, "_Z2h3jy", "x", "wx", (void *)h3), "plan h3");
    memset(&c, 0, sizeof c); c.r[0] = 1; c.r[1] = 0xDEAD; c.r[2] = 0xFFFFFFFF; c.r[3] = 0x10; c.r[13] = g + 0x1000;
    CHECK(!a32_bridge_call(&b, &c) && c.r[0] == 0 && c.r[1] == 0x11, "h3 r0 %#x r1 %#x", c.r[0], c.r[1]);

    // signed: a negative int widened to int64 keeps its sign
    CHECK(!a32_bridge_plan(&b, "_Z2h8ix", "x", "wx", (void *)h8), "plan h8");
    memset(&c, 0, sizeof c); c.r[0] = (uint32_t)-5; c.r[2] = 10; c.r[13] = g + 0x1000;
    CHECK(!a32_bridge_call(&b, &c) && c.r[0] == 5 && c.r[1] == 0, "h8 r0 %#x r1 %#x", c.r[0], c.r[1]);

    // floats: s0, then the double in d1, then the next float back-fills s1; a double result in d0
    CHECK(!a32_bridge_plan(&b, "_Z2h4fdf", "d", "fdf", (void *)h4), "plan h4");
    memset(&c, 0, sizeof c); set_sf(&c, 0, 1.5f); set_df(&c, 1, 2.25); set_sf(&c, 1, 4.0f); c.r[13] = g + 0x1000;
    why = a32_bridge_call(&b, &c);
    double d0; memcpy(&d0, &c.d[0], 8);
    CHECK(!why && gotd[0] == 1.5 && gotd[1] == 2.25 && gotd[2] == 4.0 && d0 == 7.75, "h4 %g %g %g → %g", gotd[0], gotd[1], gotd[2], d0);
    (void)sf;

    // a C name: the guest's kinds follow the host's; past r3 on the guest stack
    CHECK(!a32_bridge_plan(&b, "h5", "w", "wwwwwp", (void *)h5), "plan h5");
    memset(&c, 0, sizeof c); for (int i = 0; i < 4; i++) c.r[i] = (uint32_t)(i + 1);
    c.r[13] = g + 0x2000; gw[0x2000 / 4] = 5; gw[0x2000 / 4 + 1] = g + 0x30;
    CHECK(!a32_bridge_call(&b, &c) && c.r[0] == 15 && got[0] == g + 0x30, "h5 %u %#llx", c.r[0], (unsigned long long)got[0]);

    // a pointer the host writes through a void **: 4 bytes in the guest; one above 4 GB is refused
    CHECK(!a32_bridge_plan(&b, "_Z2h6PPv", "v", "r", (void *)h6), "plan h6");
    memset(&c, 0, sizeof c); c.r[0] = g + 0x40; gw[0x10] = 1; gw[0x11] = 0xBBBBBBBB; c.r[13] = g + 0x1000; g_put = (void *)(uintptr_t)0x12345678;
    CHECK(!a32_bridge_call(&b, &c) && gw[0x10] == 0x12345678 && gw[0x11] == 0xBBBBBBBB, "h6 %#x %#x", gw[0x10], gw[0x11]);
    g_put = (void *)(uintptr_t)0x712345678ull;
    CHECK(a32_bridge_call(&b, &c) != NULL, "h6 above 4 GB refused");
    CHECK(!a32_bridge_plan(&b, "_Z2h7v", "p", "", (void *)h7), "plan h7");
    CHECK(a32_bridge_call(&b, &c) != NULL, "a returned pointer above 4 GB refused");
    g_put = (void *)(uintptr_t)0x1000; c.r[0] = 0;
    CHECK(!a32_bridge_call(&b, &c) && c.r[0] == 0x1000, "h7 %#x", c.r[0]);

    // with a stand-in range: a host pointer above 4 GB reaches the guest as a token there, the same each time, and comes back as itself
    uint32_t plo = a32_mem_reserve(0x10000, 0x10000);
    CHECK(plo && !a32_proxy_init(plo, 0x10000), "proxy init");
    g_put = (void *)(uintptr_t)0x712345678ull;
    CHECK(!a32_bridge_plan(&b, "_Z2h6PPv", "v", "r", (void *)h6), "plan h6");
    memset(&c, 0, sizeof c); c.r[0] = g + 0x40; gw[0x10] = 0; gw[0x11] = 0xBBBBBBBB; c.r[13] = g + 0x1000;
    CHECK(!a32_bridge_call(&b, &c) && gw[0x10] - plo < 0x10000 && gw[0x11] == 0xBBBBBBBB, "h6 token %#x", gw[0x10]);
    uint32_t tok = gw[0x10];
    CHECK(!a32_bridge_plan(&b, "_Z2h7v", "p", "", (void *)h7), "plan h7");
    CHECK(!a32_bridge_call(&b, &c) && c.r[0] == tok, "h7 token %#x, want %#x", c.r[0], tok);
    uint32_t pw = 0;
    CHECK(a32_proxy_guest(0x712345678ull, &pw) && pw == tok, "a32_proxy_guest %#x, want %#x", pw, tok);
    CHECK(a32_proxy_guest(g + 0x10, &pw) && pw == g + 0x10, "a32_proxy_guest of a low address %#x", pw);
    {   /* stand-ins made and read by four threads at once: one for each pointer, the same in every thread, and back to it */
        pthread_t t[4]; static uint32_t got[4][1000];
        for (int i = 0; i < 4; i++) CHECK(!pthread_create(&t[i], NULL, proxy_thread, got[i]), "thread %d", i);
        for (int i = 0; i < 4; i++) { void *bad; pthread_join(t[i], &bad); CHECK(!bad, "thread %d: %ld tokens wrong", i, (long)(intptr_t)bad); }
        CHECK(!memcmp(got[0], got[1], sizeof got[0]) && !memcmp(got[0], got[2], sizeof got[0]) && !memcmp(got[0], got[3], sizeof got[0]), "threads' tokens differ");
    }
    {   /* the longs of a 64-bit name that a 32-bit one may spell as int: never inside an identifier, a substitution S<id>_ or a template parameter T<id>_ */
        int pos[8];
        const char *upd = "_ZN2nn5audio6server17AudioRenderSystem6UpdateEPvmS3_mPKvm";
        int np = a32_narrow_positions(upd, pos, 8);
        CHECK(np == 3 && upd[pos[0]] == 'm' && upd[pos[1]] == 'm' && upd[pos[2]] == 'm' && pos[1] == 52, "Update's longs: %d at %d %d %d", np, pos[0], pos[1], np > 2 ? pos[2] : -1);
        CHECK(a32_narrow_positions("_ZN2nn2os9LockMutexEPNS0_9MutexTypeE", pos, 8) == 0, "no long in LockMutex");
        const char *tn = "_Z1fILm16EEvPvm"; np = a32_narrow_positions(tn, pos, 8);
        CHECK(np == 2 && pos[0] == 6 && pos[1] == 14, "a template's number is no identifier's length: %d", np);
        a32_bridge b;   /* a variadic game function the host declares with its one possible argument (fcntl) */
        const char *why = a32_bridge_plan(&b, "_ZN2nn6socket5FcntlEiNS0_12FcntlCommandEz", "w", "wwz", (void *)h5);
        CHECK(!why && b.guest[2] == 'W', "Fcntl(int, FcntlCommand, ...): %s", why ? why : b.guest);
        CHECK(a32_narrow_positions("_Z1fT_m", pos, 8) == 1, "a long after a template parameter");
        CHECK(a32_narrow_positions("_Z1fSt3maxml", pos, 8) == 2, "St is no substitution: the identifier max, then two longs");
    }
    {   /* the host calling a game's function (a32_thunk_call): a pointer parameter above 4 GB becomes its stand-in, not its low half (hle_audren's renderer event) */
        const uint64_t x[8] = {0x712345678ull, 0x5ull | 0x900000000ull, g + 0x20, 0, 0, 0, 0, 0};
        uint32_t a[8];
        CHECK(!a32_thunk_args("_Z2t1PvjS_", x, a), "thunk args of t1");
        CHECK(a[0] == tok && a[1] == 5 && a[2] == g + 0x20, "thunk args %#x %#x %#x, want %#x 5 %#x", a[0], a[1], a[2], tok, g + 0x20);
        CHECK(!a32_thunk_args("unmangled", x, a) && a[0] == 0x12345678u, "an unmangled name's words as they are");
    }
    {   /* a thunk the host hands back (a game's callback it was given) is the game's own function again, not a stand-in (nn::os::SetMemoryAllocatorForThreadLocal) */
        a32_bridge_set_thunk_guest(thunk_guest);
        const uint64_t x[8] = {(uint64_t)(uintptr_t)a32_thunk(0), (uint64_t)(uintptr_t)a32_thunk(A32_THUNKS - 1), (uint64_t)(uintptr_t)a32_thunk(0) + 4, 0, 0, 0, 0, 0};
        uint32_t a[8];
        CHECK(!a32_thunk_args("_Z2t2PvS_S_", x, a), "thunk args of t2");
        CHECK(a[0] == 0x55000 && a[1] == 0x55000 + A32_THUNKS - 1, "the thunks' own functions: %#x %#x", a[0], a[1]);
        CHECK(a32_proxy_host(a[2]) == x[2], "an address inside a thunk is a host pointer like any other: %#x", a[2]);
        a32_bridge_set_thunk_guest(NULL);
    }
    CHECK(!a32_bridge_plan(&b, "_Z2h9Pv", "v", "p", (void *)h9), "plan h9");
    memset(&c, 0, sizeof c); c.r[0] = tok; c.r[13] = g + 0x1000;
    CHECK(!a32_bridge_call(&b, &c) && got[0] == 0x712345678ull, "h9 got %#llx", (unsigned long long)got[0]);
    c.r[0] = g + 0x30;
    CHECK(!a32_bridge_call(&b, &c) && got[0] == g + 0x30, "h9 a guest pointer %#llx", (unsigned long long)got[0]);
    CHECK(!a32_bridge_plan(&b, "_Z3h10PPv", "v", "r", (void *)h10), "plan h10");
    memset(&c, 0, sizeof c); c.r[0] = g + 0x40; gw[0x10] = tok; c.r[13] = g + 0x1000;
    CHECK(!a32_bridge_call(&b, &c) && got[1] == 0x712345678ull, "h10 read %#llx", (unsigned long long)got[1]);

    // an nn::fs handle is one pointer: a word in the guest, 8 bytes in the host; its value reaches the guest as a stand-in and comes back as itself
    params("_ZN2nn2fs8OpenFileEPNS0_10FileHandleEPKci", 3, "HpW");
    params("_ZN2nn2fs11GetFileSizeEPxNS0_10FileHandleE", 2, "ph");
    params("_ZN2nn2fs8ReadFileENS0_10FileHandleExPvj", 4, "hxpw");
    params("_ZN2nn2fs13OpenDirectoryEPNS0_15DirectoryHandleEPKci", 3, "HpW");
    params("_ZN2nn2fs14CloseDirectoryENS0_15DirectoryHandleE", 1, "h");
    CHECK(!a32_bridge_plan(&b, "_ZN2nn2fs8OpenFileEPNS0_10FileHandleEPKci", "w", "Qpw", (void *)hOpen), "plan OpenFile");
    memset(&c, 0, sizeof c); c.r[0] = g + 0x40; gw[0x10] = 0; gw[0x11] = 0xCCCCCCCC; c.r[1] = g + 0x30; c.r[13] = g + 0x1000;
    CHECK(!a32_bridge_call(&b, &c) && gw[0x10] - plo < 0x10000 && gw[0x11] == 0xCCCCCCCC && got[2] == 0, "OpenFile handle %#x next %#x", gw[0x10], gw[0x11]);
    CHECK(!a32_bridge_plan(&b, "_ZN2nn2fs11GetFileSizeEPxNS0_10FileHandleE", "w", "Qx", (void *)hSize), "plan GetFileSize");
    memset(&c, 0, sizeof c); c.r[0] = g + 0x50; c.r[1] = gw[0x10]; c.r[2] = 0xDEAD; c.r[3] = 0xBEEF; c.r[13] = g + 0x1000;
    CHECK(!a32_bridge_call(&b, &c) && got[3] == 0x400000000000150ull && gw[0x14] == 0x1234, "GetFileSize handle %#llx", (unsigned long long)got[3]);

    // an NVNshaderData array (count before it): {u64 data; control pointer + 4 bytes of padding} in the guest, {u64; 8-byte pointer} in the host
    CHECK(!a32_bridge_plan(&b, "nvnProgramSetShaders", "b", "pwS", (void *)hS), "plan SetShaders");
    memset(&c, 0, sizeof c); memset(got, 0, sizeof got); c.r[0] = g + 0x30; c.r[1] = 2; c.r[2] = g + 0x80; c.r[13] = g + 0x1000;
    gw[0x20] = 0x11110000; gw[0x21] = 0x1; gw[0x22] = g + 0x200; gw[0x23] = 0x5a68d480;
    gw[0x24] = 0x22220000; gw[0x25] = 0x2; gw[0x26] = tok; gw[0x27] = 0xffffffff;
    CHECK(!a32_bridge_call(&b, &c) && c.r[0] == 1, "SetShaders call");
    CHECK(got[0] == 0x111110000ull && got[1] == g + 0x200 && got[2] == 0x222220000ull && got[3] == 0x712345678ull,
          "SetShaders %#llx %#llx %#llx %#llx", (unsigned long long)got[0], (unsigned long long)got[1], (unsigned long long)got[2], (unsigned long long)got[3]);

    // NVNmappingRequest[count] (0x28 bytes): its physical pool (offset 0, 4 bytes and padding in the guest) widened; 40 of them, more than a small buffer holds
    CHECK(!a32_bridge_plan(&b, "nvnMemoryPoolMapVirtual", "b", "pwM", (void *)hM), "plan MapVirtual");
    for (int k = 0; k < 40; k++) {
        uint32_t *e = &gw[0x100 + 10 * k];
        e[0] = k & 1 ? tok : g + 0x300 + k; e[1] = 0xdeadbeef; e[2] = 0x1000 * k; e[3] = 0; e[4] = 0x2000 * k; e[5] = 1; e[6] = 0x10000; e[7] = 0; e[8] = 7; e[9] = 0x55;
    }
    memset(&c, 0, sizeof c); c.r[0] = g + 0x30; c.r[1] = 40; c.r[2] = g + 0x400; c.r[13] = g + 0x1000;
    CHECK(!a32_bridge_call(&b, &c) && c.r[0] == 1, "MapVirtual call");
    int mok = 1;
    for (int k = 0; k < 40; k++) {
        const uint64_t *m = (const uint64_t *)(gotm + 0x28 * k);
        mok &= m[0] == (k & 1 ? 0x712345678ull : g + 0x300 + k) && m[1] == 0x1000ull * k && m[2] == (0x2000ull * k | 1ull << 32) && m[3] == 0x10000 && (uint32_t)m[4] == 7;
    }
    CHECK(mok, "MapVirtual requests %#llx %#llx", (unsigned long long)((const uint64_t *)gotm)[0], (unsigned long long)((const uint64_t *)(gotm + 0x28))[0]);

    // the host's shader_data_ext (0x18 bytes: data, control, extension word); a 32-bit game's (NVN 53, Pikmin 3 Deluxe 1.2.0) are plain 16-byte NVNshaderData
    CHECK(!a32_bridge_plan(&b, "nvnProgramSetShadersExt", "b", "pwE", (void *)hE), "plan SetShadersExt");
    memset(&c, 0, sizeof c); memset(got, 0xEE, sizeof got); c.r[0] = g + 0x30; c.r[1] = 2; c.r[2] = g + 0x80; c.r[13] = g + 0x1000;
    gw[0x20] = 0x10; gw[0x21] = 0; gw[0x22] = g + 0x200; gw[0x23] = 0x1a01;
    gw[0x24] = 0x20; gw[0x25] = 0; gw[0x26] = tok; gw[0x27] = 0x1a01; gw[0x28] = 0x1000; gw[0x29] = 0;
    CHECK(!a32_bridge_call(&b, &c) && got[0] == 0x10 && got[1] == g + 0x200 && got[2] == 0 && got[3] == 0x20 && got[4] == 0x712345678ull && got[5] == 0,
          "SetShadersExt %#llx %#llx", (unsigned long long)got[1], (unsigned long long)got[4]);

    // nn::audio::AudioRendererHandle is two pointers (renderer, client state): by value two words → the host's two pointer parameters
    params("_ZN2nn5audio17OpenAudioRendererEPNS0_19AudioRendererHandleERKNS0_22AudioRendererParameterEPvj", 4, "pppw");   // handed on to the SDK's own
    params("_ZN2nn5audio18CloseAudioRendererENS0_19AudioRendererHandleE", 2, "hh");
    params("_ZN2nn5audio26RequestUpdateAudioRendererENS0_19AudioRendererHandleEPKNS0_19AudioRendererConfigE", 3, "hhp");
    params("_ZN2nn3hid20GetTouchScreenStatesILj16EEEiPNS0_16TouchScreenStateIXT_EEEi", 2, "pW");   /* a template of a number, its parameter in the argument */
    params("_ZN2nn3hid19GetTouchScreenStateILj1EEEvPNS0_16TouchScreenStateIXT_EEE", 1, "p");
    params("_ZN2nn7account12AsyncContextaSEOS1_", 1, "p");                                           /* operator= (a lower and an upper case letter) */
    CHECK(!a32_bridge_plan(&b, "_ZN2nn5audio18CloseAudioRendererENS0_19AudioRendererHandleE", "v", "pp", (void *)hCloseAR), "plan CloseAudioRenderer");
    memset(&c, 0, sizeof c); c.r[0] = 0x7a6b0010u; c.r[1] = 0x7a6b0400u; c.r[13] = g + 0x1000;
    CHECK(!a32_bridge_call(&b, &c) && got[2] == 0x7a6b0010u && got[3] == 0x7a6b0400u, "CloseAudioRenderer %#llx %#llx", (unsigned long long)got[2], (unsigned long long)got[3]);

    // a bool comes back zero-extended from its low byte; an array of pointers after its count is widened, stand-ins resolved
    CHECK(!a32_bridge_plan(&b, "hb", "b", "", (void *)hb), "plan hb");
    memset(&c, 0, sizeof c); c.r[13] = g + 0x1000;
    CHECK(!a32_bridge_call(&b, &c) && c.r[0] == 1, "hb %#x", c.r[0]);
    CHECK(!a32_bridge_plan(&b, "hA", "v", "pwA", (void *)hA), "plan hA");
    memset(&c, 0, sizeof c); c.r[0] = g + 0x10; c.r[1] = 3; c.r[2] = g + 0x80; c.r[13] = g + 0x1000;
    gw[0x80 / 4] = g + 0x100; gw[0x84 / 4] = tok; gw[0x88 / 4] = 0; gw[0x8C / 4] = 0xEEEEEEEE;
    CHECK(!a32_bridge_call(&b, &c) && got[0] == g + 0x10 && got[1] == 3 && got[2] == g + 0x100 && got[3] == 0x712345678ull && got[4] == 0,
          "hA %#llx %llu %#llx %#llx %#llx", (unsigned long long)got[0], (unsigned long long)got[1], (unsigned long long)got[2],
          (unsigned long long)got[3], (unsigned long long)got[4]);
    c.r[2] = 0; got[2] = 1;
    CHECK(!a32_bridge_call(&b, &c) && got[1] == 3 && got[2] == 0, "hA with no array: NULL to the host");

    // a function pointer the host will call: a guest function becomes what the app's hook gives (a thunk), a stand-in its host function, NULL stays
    a32_bridge_set_fn_hook(fn_hook);
    CHECK(!a32_bridge_plan(&b, "hF", "v", "Fp", (void *)hF), "plan hF");
    memset(&c, 0, sizeof c); c.r[0] = g + 0x200; c.r[1] = g + 0x300; c.r[13] = g + 0x1000;
    CHECK(!a32_bridge_call(&b, &c) && got[0] == 0x900000000ull + g + 0x200 && got[1] == g + 0x300, "hF %#llx", (unsigned long long)got[0]);
    c.r[0] = tok;
    CHECK(!a32_bridge_call(&b, &c) && got[0] == 0x712345678ull, "hF a stand-in %#llx", (unsigned long long)got[0]);
    c.r[0] = 0;
    CHECK(!a32_bridge_call(&b, &c) && got[0] == 0, "hF NULL %#llx", (unsigned long long)got[0]);

    // a thunk: a host-callable function that hands its index and x0-x7 to a32_thunk_call and returns what it returns
    {
        typedef uint64_t (*f8)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
        CHECK(a32_thunk(A32_THUNKS) == NULL && a32_thunk(-1) == NULL, "no thunk past the last");
        uint64_t r = ((f8)a32_thunk(5))(1, 2, 3, 4, 5, 6, 7, 0x800000008ull);
        CHECK(r == 0xABCD0005u && thunk_seen[0] == 5 && thunk_seen[1] == 1 && thunk_seen[8] == 0x800000008ull, "thunk 5: %#llx idx %llu x0 %llu x7 %#llx",
              (unsigned long long)r, (unsigned long long)thunk_seen[0], (unsigned long long)thunk_seen[1], (unsigned long long)thunk_seen[8]);
        r = ((f8)a32_thunk(A32_THUNKS - 1))(9, 0, 0, 0, 0, 0, 0, 0);
        CHECK(r == 0xABCD0000u + A32_THUNKS - 1 && thunk_seen[1] == 9, "the last thunk %#llx", (unsigned long long)r);
    }

    // an 8-byte struct: the host returns it in x0, the guest gives the address for it before its parameters (nn::oe::GetDesiredLanguage)
    CHECK(!a32_bridge_plan(&b, "_Z2h3jy", "X", "wx", (void *)h3), "plan h3 as a struct");
    memset(&c, 0, sizeof c); c.r[0] = g + 0x400; c.r[1] = 5; c.r[2] = 0x10; c.r[3] = 2; c.r[13] = g + 0x1000;
    *(uint64_t *)(uintptr_t)(g + 0x400) = 0;
    CHECK(!a32_bridge_call(&b, &c) && *(uint64_t *)(uintptr_t)(g + 0x400) == 0x200000015ull && c.r[0] == g + 0x400, "h3 as a struct: %#llx r0 %#x",
          (unsigned long long)*(uint64_t *)(uintptr_t)(g + 0x400), c.r[0]);

    // a host function that declares fewer parameters than the name has leaves the rest unread; refused at the plan: one that declares more, a struct the host takes by value, a variadic host
    CHECK(a32_bridge_plan(&b, "_ZN2nn2fs9CloseFileENS0_10FileHandleE", "v", "?", (void *)h2) != NULL, "a ? is refused");
    CHECK(a32_bridge_plan(&b, "_Z1fjjj", "v", "w", (void *)h2) == NULL, "fewer parameters than the name has");
    CHECK(a32_bridge_plan(&b, "_Z1fj", "v", "www", (void *)h2) != NULL, "more parameters than the name has are refused");
    CHECK(a32_bridge_plan(&b, "_Z1hPKcz", "w", "p.", (void *)h2) != NULL, "variadic is refused");

    printf(fails ? "FAIL %d\n" : "PASS\n", fails);
    return fails != 0;
}
