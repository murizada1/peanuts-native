// The 32-bit bridge (a32/a32_bridge.c) on a PC: every function the host replaces, and every NVN function it gives by name, can be called by a 32-bit game. A new HLE_FORCE
// with a type the bridge does not know would stop such a game at its first call: name the type in packer/a32/hostsigs.py (STRUCTS, or the scalar sets), or the function in
// NOT_YET below with why. Then the calls whose placing has rules of its own, with a32_hostcall standing in for the assembly
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "a32/a32_bridge.h"
#include "a32_hostsigs.h"

const char a32_thunks[8 * A32_THUNKS];
static uint64_t gx[9], gv[8], gstk[8], gout[3], gns; static int fails;
void a32_hostcall(void *fn, const uint64_t *x, const uint64_t *v, const uint64_t *stk, uint64_t n, uint64_t *out) {
    (void)fn; memcpy(gx, x, sizeof gx); memcpy(gv, v, sizeof gv); gns = n; memcpy(gstk, stk, 8 * (n < 8 ? n : 8)); memcpy(out, gout, sizeof gout);
    if (x[8]) memset((void *)(uintptr_t)x[8], 0x5A, 24);
}
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static const struct { const char *name, *why; } NOT_YET[] = {
    {"", ""},
};

static void every(const char *what, const a32_hostsig *t, size_t n) {
    int all = 0, bad = 0;
    for (size_t i = 0; i < n; i++) {
        if (!t[i].name[0]) continue;
        char b[2048]; int pos[32], np = a32_narrow_positions(t[i].name, pos, 32), known = 0; a32_bridge p;
        strcpy(b, t[i].name);   // the 32-bit spelling with every long narrowed (size_t is j there)
        for (int k = 0; k < np; k++) b[pos[k]] = t[i].name[pos[k]] == 'm' ? 'j' : 'i';
        const char *why = a32_bridge_plan(&p, b, t[i].ret, t[i].params, (void *)1); all++;
        for (size_t k = 0; k < sizeof NOT_YET / sizeof *NOT_YET; k++) known |= !strcmp(NOT_YET[k].name, t[i].name);
        CHECK(!why || known, "%s %s [%s(%s)]: %s", what, t[i].name, t[i].ret, t[i].params, why);
        CHECK(why || !known, "%s %s works now: take it out of NOT_YET", what, t[i].name);
        bad += why != NULL;
    }
    printf("%s functions a 32-bit game can call: %d of %d\n", what, all - bad, all);
}

static a32_ctx c; static uint32_t *low;   // the guest's stack, below 4 GB
static const char *call(const char *name, const char *ret, const char *params) {
    a32_bridge p; const char *why = a32_bridge_plan(&p, name, ret, params, (void *)1);
    if (why) return why;
    c.r[13] = (uint32_t)(uintptr_t)low; c.r[14] = 0x1234; memset(gx, 0, sizeof gx);
    return a32_bridge_call(&p, &c);
}
static void regs(uint32_t a, uint32_t b, uint32_t d, uint32_t e) { c.r[0] = a; c.r[1] = b; c.r[2] = d; c.r[3] = e; }

int main(void) {
    every("host", a32_hostsigs, sizeof a32_hostsigs / sizeof *a32_hostsigs);
    every("NVN", a32_nvnsigs, sizeof a32_nvnsigs / sizeof *a32_nvnsigs);
    low = mmap((void *)0x20000000, 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (low == MAP_FAILED) { printf("no memory below 4 GB here: the calls are not checked\n"); return fails != 0; }
    low += 0x1000;
    // the host declares none of the parameters, or the first ones only
    regs(1, 2, 3, 4); CHECK(!call("_ZN2nn2ec22ShowShopProductDetailsENS0_5NsUidE", "v", ""), "no parameters taken");
    regs(0x1000, 2, 3, 4); CHECK(!call("_ZN2nn4chat27RequestNextLocalCameraImageEPNS_2gs16NativeSyncHandleEPNS0_20LocalCameraVideoTypeEiS2_", "w", "ppw") && gx[0] == 0x1000 && gx[1] == 2 && gx[2] == 3,
        "the first three of four: %#llx %#llx %#llx", (unsigned long long)gx[0], (unsigned long long)gx[1], (unsigned long long)gx[2]);
    // a member function (this, not in the name) of which the host takes this alone, its first parameter a 64-bit one
    regs(0x2000, 9, 3, 4); CHECK(!call("_ZN2nn3foo3Bar3SetExi", "v", "p") && gx[0] == 0x2000, "this: %#llx", (unsigned long long)gx[0]);
    CHECK(call("_ZN2nn3foo3GetEv", "v", "ww") != NULL, "more parameters than the name has: refused");
    // a function that hands its registers on: words as they lie, four of them on the stack
    for (uint32_t i = 0; i < 4; i++) low[i] = 0x50 + i;
    regs(0x3000, 0xFFFFFFFE, 3, 4);
    CHECK(!call("_ZN2nn6fontll18ScalableFontEngine10GetAdvanceEPsS2_PiS3_jt", "x", "pxxxxxxx") && gx[0] == 0x3000 && gx[1] == 0xFFFFFFFE && gx[3] == 4 && gx[4] == 0x50 && gx[7] == 0x53 && !gns, "words handed on");
    // structs by value: 16 bytes in, 12, 16 and 24 out, a handle of 8 both ways
    regs(0x4000, 7, 0x11, 0x22); low[0] = 0x33; low[1] = 0x44;
    CHECK(!call("_ZN2nn5codec30ReleaseH264DecoderOutputBufferEPNS0_15H264DecoderTypeEjNS_2gs16NativeSyncHandleE", "v", "pwy") && gx[1] == 7 && gx[2] == 0x2200000011ull && gx[3] == 0x4400000033ull,
        "a 16-byte struct: %#llx %#llx", (unsigned long long)gx[2], (unsigned long long)gx[3]);
    uint32_t at = (uint32_t)(uintptr_t)(low + 0x100);
    memset(low + 0x100, 0xEE, 64); gout[0] = 0x200000001ull; gout[2] = 0xBAD00000003ull; regs(at, 0x5000, 0, 0);
    CHECK(!call("_ZN2nn5audio20GetInputStreamFormatEPKNS0_15InputStreamTypeE", "Y12", "p") && gx[0] == 0x5000 && low[0x100] == 1 && low[0x101] == 2 && low[0x102] == 3 && low[0x103] == 0xEEEEEEEE && c.r[0] == at, "12 bytes back");
    regs(at, 0x6000, 1, 0);
    CHECK(!call("_ZN2nn5audio24GetInputStreamStatisticsEPNS0_15InputStreamTypeEb", "Y24", "pw") && gx[0] == 0x6000 && gx[1] == 1 && gx[8] && low[0x105] == 0x5A5A5A5A && low[0x106] == 0xEEEEEEEE, "24 bytes back, through x8");
    gout[0] = 0x123456789ull; regs(at, 0x7000, 5, 0);
    CHECK(!call("nvnDeviceGetSeparateTextureHandle", "X", "pw") && gx[1] == 5 && low[0x100] == 0x23456789 && low[0x101] == 1, "a handle back");
    CHECK(c.next_pc == 0x1234, "goes on at lr");
    printf(fails ? "t_a32_bridge: %d FAILED\n" : "t_a32_bridge: ok\n", fails); return fails != 0;
}
