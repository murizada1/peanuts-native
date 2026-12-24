/* See a32_bridge.h. */
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include "a32_bridge.h"

/* ---- stand-ins for host pointers above 4 GB ----
   A slot and its hash entry are written once, under g_plock, the host pointer before the entry that names it; the readers take no lock (every call of the game
   into the host looks up several) */
static pthread_mutex_t g_plock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_plo, g_pn, g_pused;   /* the range, its slots (16 bytes each), those given */
static _Atomic uint64_t *g_phost;       /* slot → host pointer, 0 = not given */
static _Atomic uint32_t *g_phash; static uint32_t g_pmask;   /* host pointer → slot + 1, open addressing */

int a32_proxy_init(uint32_t lo, uint32_t size) {
    uint32_t n = size / 16, hn = 1;
    while (hn < 2 * n) hn <<= 1;
    _Atomic uint64_t *host = calloc(n, sizeof *host); _Atomic uint32_t *hash = calloc(hn, sizeof *hash);
    if (!lo || !n || !host || !hash) { free(host); free(hash); return -1; }
    pthread_mutex_lock(&g_plock);
    free(g_phost); free(g_phash);
    g_plo = lo; g_pn = n; g_pused = 1;   /* slot 0 unused: no token is the range's first byte */
    g_phost = host; g_phash = hash; g_pmask = hn - 1;
    pthread_mutex_unlock(&g_plock);
    return 0;
}

extern const char a32_thunks[];   /* a32_hostcall.S: 8 bytes each */
static uint32_t (*g_thunk_guest)(int);
void a32_bridge_set_thunk_guest(uint32_t (*hook)(int i)) { g_thunk_guest = hook; }

/* a host pointer as the guest sees it: itself below 4 GB, a thunk the guest function it runs, else its token; 0 = no room for it */
static int to_guest(uint64_t v, uint32_t *out) {
    if (!(v >> 32)) { *out = (uint32_t)v; return 1; }
    uint64_t th = v - (uint64_t)(uintptr_t)a32_thunks;
    if (g_thunk_guest && th < 8 * A32_THUNKS && !(th & 7)) { uint32_t fn = g_thunk_guest((int)(th / 8)); if (fn) { *out = fn; return 1; } }
    if (!g_pn) return 0;
    uint32_t j = (uint32_t)((v >> 4) * 0x9E3779B97F4A7C15ull >> 40) & g_pmask, e;
    while ((e = atomic_load_explicit(&g_phash[j], memory_order_acquire)) && g_phost[e - 1] != v) j = (j + 1) & g_pmask;
    if (e) { *out = g_plo + 16 * (e - 1); return 1; }
    int ok = 0;
    pthread_mutex_lock(&g_plock);
    while ((e = g_phash[j]) && g_phost[e - 1] != v) j = (j + 1) & g_pmask;   /* on from the free entry: another thread may have taken it */
    if (e) { *out = g_plo + 16 * (e - 1); ok = 1; }
    else if (g_pused < g_pn) {
        atomic_store_explicit(&g_phost[g_pused], v, memory_order_release);
        atomic_store_explicit(&g_phash[j], g_pused + 1, memory_order_release);
        *out = g_plo + 16 * g_pused++; ok = 1;
    }
    pthread_mutex_unlock(&g_plock);
    return ok;
}

/* a guest pointer as the host takes it: a token's host pointer, anything else itself */
static uint64_t to_host(uint32_t w) {
    if (w - g_plo >= 16 * g_pn) return w;
    if ((w - g_plo) & 15) return w;
    uint64_t v = atomic_load_explicit(&g_phost[(w - g_plo) / 16], memory_order_acquire);
    return v ? v : w;
}

/* ---- the guest's parameters from its mangled name (Itanium C++ ABI, as far as SDK function names need) ----
   Internal kinds: those of a32_guest_params, and u / U for an unsigned / signed integer smaller than 32 bits (its pointer is no n), v for void, F for a
   function type. Each substitutable component (a name's prefixes, a class, a qualified, pointer, reference or function type) gets an entry, so S<n>_
   reads as what it stands for. */
typedef struct { const char *s; char subs[256]; int nsubs, bad; } prs;

static void sub(prs *p, char k) { if (p->nsubs < 256) p->subs[p->nsubs++] = k; else p->bad = 1; }
static int digit(char c) { return c >= '0' && c <= '9'; }

static int srcname(prs *p) {
    if (!digit(*p->s)) { p->bad = 1; return 0; }
    int n = 0;
    while (digit(*p->s)) n = 10 * n + (*p->s++ - '0');
    for (int i = 0; i < n; i++) if (!p->s[i]) { p->bad = 1; return 0; }
    p->s += n;
    return 1;
}

static char builtin(char c) {
    switch (c) {
    case 'v': return 'v';
    case 'b': case 'c': case 'h': case 't': return 'u';   /* char is unsigned on ARM */
    case 'a': case 's': return 'U';
    case 'i': case 'l': return 'W';                        /* long is 32 bits in a 32-bit guest */
    case 'j': case 'm': case 'w': return 'w';              /* wchar_t is an unsigned int on ARM */
    case 'x': case 'y': return 'x';
    case 'f': return 'f';
    case 'd': case 'e': return 'd';                        /* long double is a double on ARM */
    case 'z': return '.';
    case 'n': case 'o': case 'g': return '?';
    default: return 0;
    }
}

static char type(prs *p);

static int seq(prs *p) {   /* S_ = 0, S<base 36>_ = that + 1 */
    if (*p->s == '_') { p->s++; return 0; }
    int n = 0;
    while (*p->s && *p->s != '_') {
        char c = *p->s++;
        if (digit(c)) n = 36 * n + (c - '0'); else if (c >= 'A' && c <= 'Z') n = 36 * n + (c - 'A' + 10); else { p->bad = 1; return 0; }
    }
    if (*p->s != '_') { p->bad = 1; return 0; }
    p->s++;
    return n + 1;
}

static char subref(prs *p) {   /* at the S of S<seq>_ */
    p->s++;
    int i = seq(p);
    if (p->bad || i >= p->nsubs) { p->bad = 1; return '?'; }
    return p->subs[i];
}

static void targs(prs *p) {   /* at I: template arguments to the E */
    p->s++;
    while (!p->bad && *p->s != 'E') {
        if (!*p->s) { p->bad = 1; return; }
        if (*p->s == 'L') {   /* a literal: its type, its value */
            p->s++;
            if (*p->s == '_') { p->bad = 1; return; }
            type(p);
            while (*p->s && *p->s != 'E') p->s++;
            if (*p->s != 'E') { p->bad = 1; return; }
            p->s++;
        } else if (*p->s == 'J') { targs(p); }   /* a pack: as I…E */
        else if (*p->s == 'X') {   /* an expression: only a template parameter by itself is read (XT_E, XT<number>_E) */
            if (p->s[1] != 'T') { p->bad = 1; return; }
            p->s += 2; seq(p);
            if (*p->s != 'E') { p->bad = 1; return; }
            p->s++;
        }
        else type(p);
    }
    if (!p->bad) p->s++;
}

/* Classes that hold pointers only on Horizon (a word each in a 32-bit game), 8 bytes each on the host: → how many (0: not one of them).
   One pointer: by value 'h' (a stand-in word, to_host), a pointer to one 'H' (the host writes 8 bytes: shadowed, written back with to_guest).
   Two: by value 'g', two 'h' parameters (the host takes the two pointers apart: hle_audren.c's (obj, state)); a pointer to one stays 'p': the host hands it on to the
   game's own function, so it reads the game's layout itself (dm_guest_ptr4) */
static int handle_class(const char *s, int n) {
    if ((n == 12 && !memcmp(s, "10FileHandle", 12)) || (n == 17 && !memcmp(s, "15DirectoryHandle", 17))) return 1;
    if (n == 21 && !memcmp(s, "19AudioRendererHandle", 21)) return 2;
    return 0;
}

/* a nested name N…E; fn: the function's own name, whose last component is no substitution. *templ: it ends in template arguments */
static char nested(prs *p, int fn, int *templ) {
    const char *last = NULL; int lastn = 0;   /* the last component, when it is a source name */
    p->s++;
    while (*p->s == 'r' || *p->s == 'V' || *p->s == 'K') p->s++;
    if (*p->s == 'R' || *p->s == 'O') p->s++;
    int any = 0;
    while (!p->bad && *p->s != 'E') {
        char c = *p->s;
        int name = 0;
        if (!c) { p->bad = 1; break; }
        last = NULL;
        if (digit(c)) { last = p->s; srcname(p); lastn = (int)(p->s - last); name = 1; }
        else if (c == 'S') {
            if (p->s[1] == 't') { p->s += 2; continue; }
            if (strchr("absiod", p->s[1]) && p->s[1]) { p->s += 2; any = 1; continue; }
            subref(p); any = 1; continue;                               /* a prefix seen before: no new entry */
        } else if (c == 'I') {
            targs(p);
            if (templ) *templ = *p->s == 'E';
            if (!(fn && *p->s == 'E')) sub(p, 'c');
            any = 1; continue;
        } else if (c == 'C' && digit(p->s[1])) { p->s += 2; any = 1; continue; }
        else if (c == 'D' && (p->s[1] == '0' || p->s[1] == '1' || p->s[1] == '2')) { p->s += 2; any = 1; continue; }
        else if (c == 'B') { p->s++; srcname(p); continue; }               /* an ABI tag */
        else if (c == 'L') { p->s++; continue; }
        else if (c >= 'a' && c <= 'z' && ((p->s[1] >= 'a' && p->s[1] <= 'z') || (p->s[1] >= 'A' && p->s[1] <= 'Z'))) {   /* an operator (pl, aS) */
            int cv = c == 'c' && p->s[1] == 'v', li = c == 'l' && p->s[1] == 'i';
            p->s += 2;
            if (cv) type(p); else if (li) srcname(p);
            name = 1;
        } else { p->bad = 1; break; }
        if (name) {
            if (templ) *templ = 0;
            if (!(fn && *p->s == 'E') || *p->s == 'I') sub(p, 'c');
        }
        any = 1;
    }
    if (!any) p->bad = 1;
    if (!p->bad) p->s++;
    int hn = !p->bad && !fn && last ? handle_class(last, lastn) : 0;
    if (hn) { char k = hn == 1 ? 'h' : 'g'; p->subs[p->nsubs - 1] = k; return k; }
    return 'c';
}

static char type(prs *p) {
    char c = *p->s, k;
    if (p->bad || !c) { p->bad = 1; return '?'; }
    if ((k = builtin(c))) { p->s++; return k; }
    switch (c) {
    case 'u': p->s++; srcname(p); sub(p, '?'); return '?';
    case 'D':
        if (p->s[1] == 'n') { p->s += 2; return 'w'; }
        if (p->s[1] == 's' || p->s[1] == 'u') { p->s += 2; return 'u'; }
        if (p->s[1] == 'i') { p->s += 2; return 'w'; }
        p->bad = 1; return '?';
    case 'r': case 'V': case 'K':
        p->s++; k = type(p); sub(p, k); return k;
    case 'P': case 'R': case 'O':
        p->s++; k = type(p);
        k = k == 'w' || k == 'W' ? 'n' : k == 'p' || k == 'n' || k == 'o' ? 'o' : k == 'h' ? 'H' : 'p';
        sub(p, k); return k;
    case 'F':
        p->s++;
        if (*p->s == 'Y') p->s++;
        while (!p->bad && *p->s != 'E') {
            if ((*p->s == 'R' || *p->s == 'O') && p->s[1] == 'E') { p->s++; continue; }
            type(p);
        }
        if (!p->bad) p->s++;
        sub(p, 'F'); return 'F';
    case 'A':
        p->s++;
        while (digit(*p->s)) p->s++;
        if (*p->s != '_') { p->bad = 1; return '?'; }
        p->s++; type(p); sub(p, 'p'); return 'p';
    case 'M': p->s++; type(p); type(p); sub(p, '?'); return '?';
    case 'T': p->s++; seq(p); sub(p, '?'); return '?';
    case 'S':
        if (p->s[1] == 't') {
            p->s += 2; srcname(p); sub(p, 'c');
            if (*p->s == 'I') { targs(p); sub(p, 'c'); }
            return 'c';
        }
        if (p->s[1] && strchr("absiod", p->s[1])) {
            p->s += 2;
            if (*p->s == 'I') { targs(p); sub(p, 'c'); }
            return 'c';
        }
        k = subref(p);
        if (*p->s == 'I') { targs(p); sub(p, 'c'); return 'c'; }
        return k;
    case 'N': return nested(p, 0, NULL);
    default:
        if (digit(c)) {
            srcname(p); sub(p, 'c');
            if (*p->s == 'I') { targs(p); sub(p, 'c'); }
            return 'c';
        }
        p->bad = 1; return '?';
    }
}

int a32_guest_params(const char *name, char *out, int max) {
    if (strncmp(name, "_Z", 2)) return -2;
    prs p; memset(&p, 0, sizeof p); p.s = name + 2;
    int templ = 0;
    char c = *p.s;
    if (c == 'N') nested(&p, 1, &templ);
    else if (digit(c)) { srcname(&p); if (*p.s == 'I') { sub(&p, 'c'); targs(&p); templ = 1; } }
    else if (c == 'S' && p.s[1] == 't') { p.s += 2; srcname(&p); if (*p.s == 'I') { sub(&p, 'c'); targs(&p); templ = 1; } }
    else if (c >= 'a' && c <= 'z' && p.s[1] >= 'a' && p.s[1] <= 'z') { int cv = c == 'c' && p.s[1] == 'v'; p.s += 2; if (cv) type(&p); }
    else return -1;
    if (templ && !p.bad) type(&p);   /* a template function's name encodes its return type first */
    int n = 0;
    if (*p.s == 'v' && (!p.s[1] || p.s[1] == '.')) p.s++;
    while (!p.bad && *p.s && *p.s != '.') {
        char k = type(&p);
        if (k == 'u') k = 'w'; else if (k == 'U') k = 'W'; else if (k == 'F' || k == 'v') k = '?';
        if (n + 2 >= max) return -1;
        if (k == 'g') { out[n++] = 'h'; k = 'h'; }   /* a two-pointer handle by value: two words, two host parameters */
        out[n++] = k;
    }
    if (p.bad) return -1;
    out[n] = 0;
    return n;
}

uint64_t a32_proxy_host(uint32_t w) { return to_host(w); }
int a32_proxy_guest(uint64_t h, uint32_t *w) { return to_guest(h, w); }

int a32_narrow_positions(const char *n64, int *pos, int max) {
    size_t len = strlen(n64); int np = 0;
    if (strncmp(n64, "_Z", 2)) return 0;
    for (size_t i = 2; i < len;) {
        char ch = n64[i];
        if (ch >= '0' && ch <= '9') { size_t k = 0; while (i < len && n64[i] >= '0' && n64[i] <= '9') k = 10 * k + (size_t)(n64[i++] - '0'); i += k; continue; }   /* an identifier */
        if (ch == 'L' && i + 2 < len && n64[i + 1] >= 'a' && n64[i + 1] <= 'z' && n64[i + 2] >= '0' && n64[i + 2] <= '9') {   /* L<type><number>E: a literal, its digits no length */
            if ((n64[i + 1] == 'm' || n64[i + 1] == 'l') && np < max) pos[np++] = (int)i + 1;
            while (i < len && n64[i] != 'E') i++;
            continue;
        }
        if ((ch == 'S' || ch == 'T') && i + 1 < len && (n64[i + 1] == '_' || (n64[i + 1] >= '0' && n64[i + 1] <= '9') || (n64[i + 1] >= 'A' && n64[i + 1] <= 'Z'))) {
            i++; while (i < len && n64[i] != '_') i++;   /* S<id>_ / T<id>_: a reference, its digits no length */
            i++; continue;
        }
        if ((ch == 'm' || ch == 'l') && np < max) pos[np++] = (int)i;
        i++;
    }
    return np;
}

const char *a32_thunk_args(const char *name, const uint64_t *x, uint32_t a[8]) {
    char g[A32_BRIDGE_MAX + 2];
    int gn = a32_guest_params(name, g, (int)sizeof g);
    for (int k = 0; k < 8; k++) {
        a[k] = (uint32_t)x[k];
        if (k < gn && strchr("pnoH", g[k]) && (x[k] >> 32) && !to_guest(x[k], &a[k])) return "a pointer above 4 GB, with no stand-in left for it";
    }
    return NULL;
}

static void *(*g_fn_hook)(uint32_t);
void a32_bridge_set_fn_hook(void *(*hook)(uint32_t guest_fn)) { g_fn_hook = hook; }

/* ---- thunks ---- */
void *a32_thunk(int i) { return i >= 0 && i < A32_THUNKS ? (void *)(a32_thunks + 8 * i) : NULL; }

/* ---- the plan ---- */
static char from_host(char h) {
    switch (h) {
    case 'w': return 'w'; case 'x': return 'x'; case 'z': return 'w'; case 'p': case 'Q': case 'A': case 'B': case 'F': case 'S': case 'M': case 'E': return 'p'; case 'q': return 'n'; case 'r': return 'o';
    case 'f': return 'f'; case 'd': return 'd'; default: return '?';
    }
}

static int fits(char g, char h) {   /* a guest kind the host's parameter can take */
    switch (g) {
    case 'w': case 'W': return strchr("wxzp", h) != NULL;
    case 'x': return strchr("wxz", h) != NULL;
    case 'p': case 'n': case 'o': return strchr("pqQrABFSMEwxz", h) != NULL;
    case 'c': return strchr("wxzy", h) != NULL;
    case 'h': return strchr("wxzp", h) != NULL;
    case 'H': return strchr("pqQr", h) != NULL;
    case 'f': return h == 'f';
    case 'd': return h == 'd';
    default: return 0;
    }
}

/* whether the host's hn parameters read what the guest passes for a name with gn, its this before them (self) or not; in g then */
static int takes(char *g, int gn, const char *h, int hn, int self) {
    if (hn > gn + self) return 0;
    for (int i = 0; i < hn; i++) if (!fits(i < self ? 'p' : g[i - self], h[i])) return 0;
    if (self) { memmove(g + 1, g, (size_t)gn + 1); g[0] = 'p'; }
    return 1;
}
/* a host function declared with this and seven 64-bit integers hands all its registers on to the game's own function (hle_fontll.c) */
static int hands_on(const char *h) { return !strcmp(h, "pxxxxxxx"); }

const char *a32_bridge_plan(a32_bridge *b, const char *name32, const char *ret, const char *params, void *fn) {
    memset(b, 0, sizeof *b);
    b->fn = fn; b->ret = ret[0];
    for (const char *s = ret + (ret[0] != 0); *s; s++) b->ret_size = (uint8_t)(10 * b->ret_size + (*s - '0'));
    int hn = (int)strlen(params);
    if (hn > A32_BRIDGE_MAX) return "more parameters than the bridge takes";
    if (strchr(params, '?') || strchr(params, '.')) return "a parameter the bridge cannot place (a struct by value, an unknown type, or ...)";
    if (!strchr("vbwxXYzpfdqQr", b->ret) || !b->ret) return "a return value the bridge cannot place (a struct by value or an unknown type)";
    memcpy(b->host, params, (size_t)hn); b->n = hn;
    char g[A32_BRIDGE_MAX + 2];
    int gn = a32_guest_params(name32, g, (int)sizeof g);
    if (gn == -1) return "the 32-bit name is not one the bridge reads";
    if (gn == -2) { for (int i = 0; i < hn; i++) g[i] = from_host(params[i]); gn = hn; }
    else if (hands_on(params)) { memcpy(g, "pwwwwwww", 9); gn = hn; }   /* the guest's words as they lie: r0 to r3, then the stack */
    else {
        if (gn > 0 && g[gn - 1] == '.' && gn == hn && (params[hn - 1] == 'w' || params[hn - 1] == 'z')) g[gn - 1] = 'W';   /* a variadic function the host declares with its one argument (fcntl): the next word */
        int member = params[0] == 'p';   /* the name of a member function does not say so, nor count this */
        if (hn > gn + member) return "the 32-bit name has fewer parameters than the host function";
        if (gn == hn - 1 ? !takes(g, gn, params, hn, 1) : !takes(g, gn, params, hn, 0) && !(member && takes(g, gn, params, hn, 1)))
            return "a parameter of the 32-bit name the host function takes as another kind";
    }
    if (gn == -2) for (int i = 0; i < hn; i++) if (!fits(g[i], params[i])) return "a parameter the bridge does not know for a C function";
    memcpy(b->guest, g, (size_t)hn); b->guest[hn] = 0;
    return NULL;
}

/* ---- the call ---- */
/* Arrays of the structs with a pointer in them (hostsigs' STRUCT_ARRAYS), counted by the last host int before them: the pointer is 4 bytes and 4 of padding in the guest
   (each field after it 8-aligned), 8 in the host, the other fields where they are. A copy is made for the call: each guest element (gsize bytes) at the host's stride
   (hsize, the rest zero), its pointer widened (to_host) */
static const struct { char kind; uint32_t gsize, hsize, ptr; } g_structs[] = {
    {'S', 16, 16, 8},      /* NVNshaderData {NVNbufferAddress data; const void *control} */
    {'M', 0x28, 0x28, 0},  /* NVNmappingRequest (nvn_vpool.c's map_req) {NVNmemoryPool *phys; int64 poff, voff; uint64 size; int32 storage class} */
    {'E', 16, 0x18, 8},    /* nvn_program.c's shader_data_ext {data; control; uint64 ext} (NVN 55); a 32-bit game's (NVN 53) are plain NVNshaderData: ext 0 */
};
typedef struct { a32_ctx *c; uint32_t ncrn, nsaa, sfree; int vstack; } gargs;

static uint32_t gword(gargs *a) {
    if (a->ncrn < 4) return a->c->r[a->ncrn++];
    uint32_t w = *(volatile uint32_t *)(uintptr_t)a->nsaa; a->nsaa += 4; return w;
}
static uint64_t gdword(gargs *a) {
    if (a->ncrn & 1) a->ncrn++;
    if (a->ncrn <= 2) { uint64_t v = a->c->r[a->ncrn] | (uint64_t)a->c->r[a->ncrn + 1] << 32; a->ncrn += 2; return v; }
    a->ncrn = 4; a->nsaa = (a->nsaa + 7) & ~7u;
    uint64_t v = *(volatile uint32_t *)(uintptr_t)a->nsaa | (uint64_t)*(volatile uint32_t *)(uintptr_t)(a->nsaa + 4) << 32;
    a->nsaa += 8; return v;
}
static uint32_t gsingle(gargs *a) {   /* the lowest free s register (back-filling), else the stack */
    if (!a->vstack) for (int i = 0; i < 16; i++) if (a->sfree >> i & 1) { a->sfree &= ~(1u << i); return (uint32_t)(a->c->d[i / 2] >> (32 * (i & 1))); }
    a->vstack = 1;
    uint32_t w = *(volatile uint32_t *)(uintptr_t)a->nsaa; a->nsaa += 4; return w;
}
static uint64_t gdouble(gargs *a) {
    if (!a->vstack) for (int i = 0; i < 16; i += 2) if ((a->sfree >> i & 3) == 3) { a->sfree &= ~(3u << i); return a->c->d[i / 2]; }
    a->vstack = 1; a->nsaa = (a->nsaa + 7) & ~7u;
    uint64_t v = *(volatile uint32_t *)(uintptr_t)a->nsaa | (uint64_t)*(volatile uint32_t *)(uintptr_t)(a->nsaa + 4) << 32;
    a->nsaa += 8; return v;
}

const char *a32_bridge_call(const a32_bridge *b, a32_ctx *c) {
    uint64_t x[9] = {0}, v[8] = {0}, stk[2 * A32_BRIDGE_MAX + 1], out[3], big[32];   /* x[8]: x8 */
    uint64_t shadow[A32_BRIDGE_MAX]; uint32_t shadow_at[A32_BRIDGE_MAX]; char shadow_ptr[A32_BRIDGE_MAX];
    uint64_t apool[64]; uint32_t napool = 0, count = 0;   /* widened arrays ('A'), counted by the last host int before them */
    uint64_t spool[128]; uint8_t *sheap = NULL; size_t nspool = 0;   /* copied struct arrays (g_structs): here, a long one on the heap */
    int nx = 0, nv = 0, ns = 0, nsh = 0;
    gargs a = {c, 0, c->r[13], 0xFFFF, 0};
    uint32_t ret_at = b->ret == 'X' || (b->ret == 'Y' && b->ret_size > 4) ? gword(&a) : 0;   /* a struct over 4 bytes: the guest's address for it comes before the parameters */
    if (b->ret == 'Y' && b->ret_size > 16) x[8] = (uint64_t)(uintptr_t)big;
    for (int i = 0; i < b->n; i++) {
        char g = b->guest[i], h = b->host[i];
        uint64_t val;
        if (h == 'y') {   /* 16 bytes by value: four words of the guest's, two registers of the host's or two slots of its stack */
            uint64_t w[4]; for (int k = 0; k < 4; k++) w[k] = gword(&a);
            uint64_t *to = nx <= 6 ? &x[nx] : &stk[ns];
            if (nx <= 6) nx += 2; else { nx = 8; ns += 2; }
            to[0] = w[0] | w[1] << 32; to[1] = w[2] | w[3] << 32; continue;
        }
        if (g == 'f') val = gsingle(&a);
        else if (g == 'd') val = gdouble(&a);
        else if (g == 'x' || (g == 'c' && h == 'x')) val = gdword(&a);
        else {
            uint32_t w = gword(&a);
            val = g == 'W' && (h == 'x' || h == 'z') ? (uint64_t)(int64_t)(int32_t)w : h == 'p' || g == 'h' ? to_host(w) : w;
            if (h == 'w') count = w;
            if (h == 'F' && w) {   /* a function the host will call: a host function's stand-in is that function, a guest one gets a thunk */
                val = to_host(w);
                if (val == w) {
                    void *t = g_fn_hook ? g_fn_hook(w) : NULL;
                    if (!t) return "a guest function the host would call, with no thunk for it";
                    val = (uint64_t)(uintptr_t)t;
                }
            }
            if (h == 'B') { gargs next = a; count = gword(&next); }
            if ((h == 'A' || h == 'B') && w) {
                if (count > 64 - napool) return "an array of pointers longer than the bridge takes";
                for (uint32_t k = 0; k < count; k++) apool[napool + k] = to_host(*(volatile uint32_t *)(uintptr_t)(w + 4 * k));
                val = (uint64_t)(uintptr_t)&apool[napool]; napool += count;
            }
            if ((h == 'S' || h == 'M' || h == 'E') && w) {
                unsigned si = 0; while (g_structs[si].kind != h) si++;
                uint32_t gs = g_structs[si].gsize, hs = g_structs[si].hsize, po = g_structs[si].ptr;
                if (count > 0x10000) return "a struct array longer than the bridge takes";
                size_t need = (size_t)count * hs;
                uint8_t *dst;
                if (!sheap && nspool + need <= sizeof spool) { dst = (uint8_t *)spool + nspool; nspool += (need + 7) & ~(size_t)7; }
                else {
                    if (sheap) return "two long struct arrays in one call";
                    if (!(sheap = malloc(need ? need : 1))) return "no memory for a struct array";
                    dst = sheap;
                }
                memset(dst, 0, need);
                for (uint32_t k = 0; k < count; k++) {
                    memcpy(dst + (size_t)k * hs, (const void *)(uintptr_t)(w + k * gs), gs);
                    uint64_t p = to_host(*(volatile uint32_t *)(uintptr_t)(w + k * gs + po));
                    memcpy(dst + (size_t)k * hs + po, &p, 8);
                }
                val = (uint64_t)(uintptr_t)dst;
            }
            if (w && (h == 'r' || g == 'H' || (g == 'n' && (h == 'q' || h == 'Q')))) {   /* the host writes 8 bytes where the guest has 4 */
                shadow_at[nsh] = w; shadow_ptr[nsh] = h == 'r' || g == 'H';
                shadow[nsh] = *(volatile uint32_t *)(uintptr_t)w;
                if (shadow_ptr[nsh]) shadow[nsh] = to_host((uint32_t)shadow[nsh]);   /* a pointer the host may read first */
                val = (uint64_t)(uintptr_t)&shadow[nsh++];
            }
        }
        if (h == 'f' || h == 'd') { if (nv < 8) v[nv++] = val; else stk[ns++] = val; }
        else { if (nx < 8) x[nx++] = val; else stk[ns++] = val; }
    }
    a32_hostcall(b->fn, x, v, stk, (uint64_t)ns, out);
    free(sheap);
    for (int i = 0; i < nsh; i++) {
        uint32_t w = (uint32_t)shadow[i];
        if (shadow_ptr[i] && !to_guest(shadow[i], &w)) return "the host wrote a pointer above 4 GB where the guest keeps one (no stand-in for it)";
        *(volatile uint32_t *)(uintptr_t)shadow_at[i] = w;
    }
    switch (b->ret) {
    case 'v': break;
    case 'b': c->r[0] = (uint8_t)out[0]; break;
    case 'w': case 'z': c->r[0] = (uint32_t)out[0]; break;
    case 'x': c->r[0] = (uint32_t)out[0]; c->r[1] = (uint32_t)(out[0] >> 32); break;
    case 'X': memcpy((void *)(uintptr_t)ret_at, out, 8); c->r[0] = ret_at; break;
    case 'Y': {
        uint64_t two[2] = {out[0], out[2]};
        if (b->ret_size <= 4) { c->r[0] = (uint32_t)out[0]; break; }
        memcpy((void *)(uintptr_t)ret_at, b->ret_size > 16 ? big : two, b->ret_size); c->r[0] = ret_at; break;
    }
    case 'p': case 'q': case 'Q': case 'r':
        if (!to_guest(out[0], &c->r[0])) return "the host returned a pointer above 4 GB (no stand-in for it)";
        break;
    case 'f': c->d[0] = (c->d[0] & ~0xFFFFFFFFull) | (uint32_t)out[1]; break;
    case 'd': c->d[0] = out[1]; break;
    }
    c->next_pc = c->r[14];
    return NULL;
}
