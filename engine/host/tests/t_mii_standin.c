// The MiiModel stand-in (hle_mii.c dm_mii_standin): the textures a head draws without looking whether they are there. New Super Mario Bros. U Deluxe (SDK 4.4.0, 32-bit) registers the
// cap's, the nose line's and the glasses' texture of every Mii it shows: an entry of size 0 makes no texture, and the game asked NVN for the flags of NULL
#include "../hle.h"
#undef HLE_FORCE_BIG
#define HLE_FORCE_BIG HLE_FORCE   // without its ARM64 entry, which a PC cannot assemble
#include "../hle_mii.c"
#include <assert.h>
uint64_t dm_entropy64(void) { return 1; }
void dm_log(const char *fmt, ...) { (void)fmt; }
void dm_bigstack_enter(void) {}
void dm_applet_enter(const char *name) { (void)name; }
void dm_applet_leave(void) {}

typedef struct { uint32_t at, size, stored, p[2]; uint16_t w, h; uint8_t format, mips, kind, pad; } __attribute__((packed)) tex_t;   // one entry: the data, then the texture (+0x14)
_Static_assert(sizeof(tex_t) == 0x1c, "a texture entry is 0x1c bytes");
enum { HATS = 0, EYES = 132, GLASSES = 244, MOLES = 264, NOSELINES = 309, PARTS = 327 };

static void check(const char *path) {
    static uint8_t b[0x10000]; FILE *f = fopen(path, "rb"); assert(f); size_t n = fread(b, 1, sizeof b, f); fclose(f);
    const tex_t *t = (const tex_t *)(b + 0x64);
    for (int i = 0; i < PARTS; i++) {
        int drawn = i < EYES || (i >= GLASSES && i < MOLES) || i >= NOSELINES;
        if (!drawn) { assert(!t[i].size); continue; }   // drawn into the face and mask: skipped when absent
        assert(t[i].size && t[i].w && t[i].h && t[i].mips == 1);
        assert(t[i].size <= *(uint32_t *)(b + 0xc) && (size_t)t[i].at + t[i].stored <= n);   // within the pool's share of a part, and within the file
        const uint8_t *z = b + t[i].at; uint32_t len = z[3] | z[4] << 8;                     // one stored deflate block
        assert((z[0] << 8 | z[1]) % 31 == 0 && z[2] == 1 && len == t[i].size && (z[5] | z[6] << 8) == (~len & 0xffff) && t[i].stored == len + 11);
        uint32_t a = 1, c = 0; for (uint32_t k = 0; k < len; k++) { assert(!z[7 + k]); a = (a + z[7 + k]) % 65521; c = (c + a) % 65521; }   // blank
        const uint8_t *e = z + 7 + len; assert((c << 16 | a) == ((uint32_t)e[0] << 24 | e[1] << 16 | e[2] << 8 | e[3]));
    }
}
int main(int argc, char **argv) {
    assert(argc == 2 && dm_mii_standin(argv[1]));
    static const char *tex[] = {"NXTextureLowLinear.dat", "NXTextureLowSRGB.dat", "NXTextureMidLinear.dat", "NXTextureMidSRGB.dat"};
    for (int i = 0; i < 4; i++) { char p[1200]; snprintf(p, sizeof p, "%s/%s", argv[1], tex[i]); check(p); }
    printf("Mii stand-in: the cap, glasses and nose line have a blank texture, the parts drawn into the face none: ok\n");
    return 0;
}
