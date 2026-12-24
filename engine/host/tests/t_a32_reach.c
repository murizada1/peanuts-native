// What the host hands a 32-bit game (dm.h dm_for_guest, dm_guest_ptr4) lies below 4 GB and has the game's 4-byte layout: the shared fonts, the C library's local time, the software
// keyboard's texts. Each case is a pointer the game follows or a struct it holds by its own size; t_shared_font, t_time and t_swkbd look at a 64-bit game's. No device, no font, no game
#include "../hle.h"
#undef HLE_FORCE_BIG
#define HLE_FORCE_BIG HLE_FORCE   // without its ARM64 entry, which a PC cannot assemble
#include "../hle_sdk16.c"
#include "../hle_time.c"
#include "../hle_swkbd.c"
#include <assert.h>

module_t *g_mod; int g_nmod; uint64_t g_t0_ns;
static void *bound;
void dm_applet_enter(const char *name) { (void)name; }
void dm_applet_leave(void) {}
uint64_t now_ns(void) { return 0; }
uint64_t guest_ns(void) { return 0; }
void guest_clock_freeze_for(int reason, int on) { (void)reason; (void)on; }
void dm_host_helper_qos(plat_qos_t q) { (void)q; }
uint64_t plat_clock_ns(clockid_t c) { (void)c; return 0; }
int dm_sdk_major(void) { return 9; }
int dm_sdk_ounce(void) { return 0; }
int dm_game_imports(const char *prefix) { (void)prefix; return 0; }
module_t *module_of(const void *p) { (void)p; return NULL; }
void dm_backtrace(uint64_t fp) { (void)fp; }
void *guest_sym(const char *name) { (void)name; return NULL; }
void hle_bind_system_event(void *ev, int autoclear) { (void)autoclear; bound = ev; }
void hle_signal_system_event(void *ev) { bound = ev; }
void hle_clear_system_event(void *ev) { (void)ev; }
int hle_signal_system_event_binding(uint64_t b) { (void)b; return 0; }
uint64_t hle_system_event_binding(void *ev) { (void)ev; return 0; }
uint32_t hle_hid_connected_npad(void) { return 0; }
int front_text_input(const char *t, const char *s, const char *g, const char *i, int m, char *o, int c) { (void)t; (void)s; (void)g; (void)i; (void)m; (void)o; (void)c; return -1; }

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
static uint8_t *low, *low_at;   // the 32-bit game's side of the address space
static void *keep(size_t n) { void *p = low_at; low_at += (n + 15) & ~(size_t)15; assert(low_at < low + (8 << 20)); return p; }
static int reach(const void *p) { return (uintptr_t)p < 1ull << 32; }

static const uint32_t *set_text;   // SetInitialTextUtf8's ARM code
static void *code(const char *name) { return strstr(name, "SetInitialTextUtf8") ? (void *)(uintptr_t)set_text : NULL; }
static char asked[64];
static int type_it(const char *t, const char *s, const char *g, const char *i, int m, char *o, int c) { (void)s; (void)g; (void)m; snprintf(asked, sizeof asked, "%s|%s", t, i); snprintf(o, (size_t)c, "Oliver"); return 1; }

static void font_file(const char *path) {   // the least that passes for a TrueType font: five tables of 8 bytes behind their directory
    static const char *names[] = {"head", "cmap", "glyf", "loca", "maxp"};
    uint8_t o[12 + 5 * 24] = {0, 1, 0, 0, 0, 5};
    for (int i = 0; i < 5; i++) { uint8_t *r = o + 12 + 16 * i; memcpy(r, names[i], 4); r[11] = (uint8_t)(92 + 8 * i); r[15] = 8; }
    FILE *f = fopen(path, "wb"); assert(f && fwrite(o, 1, sizeof o, f) == sizeof o); fclose(f); setenv("DM_SHARED_FONT", path, 1);
}
static void fonts32(void) {
    int n = 0; uint32_t f[6 * 3 + 2]; memset(f, 0xEE, sizeof f);
    CHECK(reach(h_pl_Addr(0)), "the font itself: %p", h_pl_Addr(0));
    CHECK(h_pl_GetSharedFont(&n, (void *)f, 6, 0) && n == 6, "every font");
    for (int t = 0; t < 6; t++) CHECK(f[3 * t] == (uint32_t)t && f[3 * t + 1] && f[3 * t + 2] == 132, "font %d: type %u address %#x size %u", t, f[3 * t], f[3 * t + 1], f[3 * t + 2]);
    CHECK(f[18] == 0xEEEEEEEE, "12 bytes a font: nothing past the last");
}

int main(int argc, char **argv) {
    char ttf[1024]; snprintf(ttf, sizeof ttf, "%s.ttf", argc > 1 ? argv[1] : argv[0]); font_file(ttf); setenv("TZ", "UTC", 1); tzset();
    int64_t t = 1735084800;   // 2024-12-25 00:00:00 UTC
    struct tm *r = h_localtime(&t); CHECK(r->tm_year == 124 && r->tm_mon == 11 && r->tm_mday == 25, "a 64-bit game's local time");
    void *slot = NULL; static uint8_t own[32] = {7}; CHECK(dm_for_guest(&slot, own, 32) == own && !slot, "a 64-bit game gets the host's own");

    // ---- from here on the game is a 32-bit one
    low = low_at = mmap((void *)0x30000000, 8 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (low == MAP_FAILED) { printf("no memory below 4 GB here: nothing more to check\n"); return fails != 0; }
    dm_guest_ptr4 = 1; dm_guest_low_keep = keep; dm_guest_code = code;
    static const struct { const char *build, *ver; } vers[] = {DM_GAME_DISPLAY_VERSIONS}; char ver[16];   // its modules are not in g_mod: dm_guest_build names its main
    for (unsigned i = 0; i < sizeof vers / sizeof *vers; i++) {
        const char *want = vers[i].ver; for (unsigned k = i; k < sizeof vers / sizeof *vers; k++) if (!strcmp(vers[k].build, vers[i].build)) want = vers[k].ver;   // two versions of one main: the later row
        dm_guest_build = vers[i].build; h_oe_DispVer(ver); CHECK(!strcmp(ver, want), "display version %s, not %s", ver, want);
    }
    dm_guest_build = "0"; h_oe_DispVer(ver); CHECK(!strcmp(ver, "1.0.0"), "an unknown build's display version %s", ver);
    uint8_t *a = dm_for_guest(&slot, own, 32); CHECK(reach(a) && a[0] == 7 && dm_for_guest(&slot, own, 32) == a, "one copy it can reach, kept");
    void *ev = h_time_NcEvent(NULL); CHECK(reach(ev) && bound == ev && h_time_NcEvent(NULL) == ev, "an event it waits on: %p", ev);

    uint32_t *g = keep(64); memset(g, 0xEE, 64); g[14] = (uint32_t)t; g[15] = 0x12345678;   // a 4-byte time_t, something else behind it
    CHECK((void *)h_localtime_r((int64_t *)(void *)&g[14], (void *)g) == (void *)g, "localtime_r gives its buffer back");
    CHECK(g[5] == 124 && g[4] == 11 && g[3] == 25 && g[2] == 0 && g[6] == 3 && g[7] == 359, "the nine ints: %u-%u-%u", g[5], g[4], g[3]);
    CHECK(g[11] == 0xEEEEEEEE, "44 bytes: the host's 56 would run over what is behind it");
    g[15] = 0; r = h_localtime((int64_t *)(void *)&g[14]); CHECK(reach(r) && r->tm_mday == 25, "localtime's own buffer: %p", (void *)r);
    fonts32();

    // the keyboard: mov r4, r0; ldr r1, [r4, #0x4a8] in SetInitialTextUtf8; a String of two words
    static const uint32_t arm[] = {0xE92D4070, 0xE1A04000, 0xE5941020, 0xE59414A8, 0xE8BD8070}; set_text = arm;
    swkbd_layout_from_sdk(); CHECK(g_swkbd_layout.work == 0x4A8, "the work buffer's place: %#x", g_swkbd_layout.work);
    uint8_t *arg = keep(0x600), *work = keep(0x100); uint32_t *str = keep(16); char *buf = keep(32);
    memcpy(arg + ARG_HEADER, u"Name", 8); arg[ARG_UTF8] = 1; *(int32_t *)(void *)(arg + ARG_MAXLEN) = 12; *(int32_t *)(void *)(arg + ARG_INIT_OFF) = 0x14; *(int32_t *)(void *)(arg + ARG_INIT_LEN) = 3;
    memcpy(work + 0x14, u"Oli", 6); *(uint32_t *)(void *)(arg + 0x4A8) = (uint32_t)(uintptr_t)work;
    str[0] = (uint32_t)(uintptr_t)buf; str[1] = 32; str[2] = 0xEEEEEEEE; memset(buf, 0x55, 32);
    CHECK(swkbd_show(str, arg, type_it) == RES_OK && !strcmp(asked, "Name|Oli") && !strcmp(buf, "Oliver"), "asked '%s', got '%.8s'", asked, buf);
    CHECK(str[0] == (uint32_t)(uintptr_t)buf && str[1] == 32 && str[2] == 0xEEEEEEEE, "the String is only read");
    static const uint32_t none[] = {0xE12FFF1E}; set_text = none; swkbd_layout_from_sdk(); CHECK(g_swkbd_layout.work < 0, "not found");
    CHECK(swkbd_show(str, arg, type_it) == RES_OK && !strcmp(asked, "Name|"), "then without the first text: '%s'", asked);
    printf(fails ? "t_a32_reach: %d FAILED\n" : "t_a32_reach: ok\n", fails); return fails != 0;
}
