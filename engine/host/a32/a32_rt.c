/* The a32 runtime core: see a32_rt.h. */
#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "a32_rt.h"

enum { CODE_HEADER = 32, TABLE_HEADER = 16, FORMAT = 2, VENEER = 32, RET = 8 };
#define MAP_LEN(size) (((size_t)(size) + RET + 0xFFFF) & ~(size_t)0xFFFF)   /* behind the code: what a32_module_ret branches to */

a32_page a32_index[65536];

#define THUMB_ENTRY (1u << 31)   /* a table entry for a Thumb address (packer/a32/thumb.py): only an odd guest address takes it */

static uint32_t u32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

int a32_code_parse(const uint8_t *cf, size_t cl, const uint8_t *tf, size_t tl, a32_code_file *o) {
    if (cl < CODE_HEADER || tl < TABLE_HEADER || memcmp(cf, "A32C", 4) || memcmp(tf, "A32T", 4)) return -1;
    if (u32(cf + 4) != FORMAT || u32(tf + 4) != FORMAT) return -1;
    o->code_lo = u32(cf + 8); o->code_size = u32(cf + 12); o->n_relocs = u32(cf + 16); o->table_n = u32(cf + 20);
    if (u32(tf + 8) != o->code_lo || u32(tf + 12) != o->table_n) return -1;
    if (CODE_HEADER + (size_t)o->code_size + 4 * (size_t)o->n_relocs != cl || TABLE_HEADER + 4 * (size_t)o->table_n != tl) return -1;
    if (o->code_size < VENEER || (o->code_size & 3)) return -1;
    o->code = cf + CODE_HEADER; o->relocs = (const uint32_t *)(cf + CODE_HEADER + o->code_size); o->table = (const uint32_t *)(tf + TABLE_HEADER);
    return 0;
}

int a32_module_map(a32_module *m, const a32_code_file *f, uint32_t base, const char *name) {
    size_t len = MAP_LEN(f->code_size);
    uint8_t *code = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (code == MAP_FAILED) return -1;
    memcpy(code, f->code, f->code_size);
    for (uint32_t i = 0; i < f->n_relocs; i++) {   /* module.rebase: a movz/movk pair holding a module offset */
        uint32_t at = f->relocs[i], lo, hi;
        if (at + 8 > f->code_size) { munmap(code, len); return -1; }
        memcpy(&lo, code + at, 4); memcpy(&hi, code + at + 4, 4);
        uint32_t v = ((lo >> 5) & 0xFFFF) | ((hi >> 5) & 0xFFFF) << 16;
        v += base;
        lo = (lo & ~(0xFFFFu << 5)) | (v & 0xFFFF) << 5; hi = (hi & ~(0xFFFFu << 5)) | (v >> 16) << 5;
        memcpy(code + at, &lo, 4); memcpy(code + at + 4, &hi, 4);
    }
    uint64_t stub = (uint64_t)(uintptr_t)a32_exit_stub;
    memcpy(code + 8, &stub, 8);
    stub = (uint64_t)(uintptr_t)a32_jump_stub;
    memcpy(code + 24, &stub, 8);
    uint32_t ret[2] = {0x2A0E03EFu /* mov w15, w14 */, 0x14000000u | (((16 - (f->code_size + 4)) >> 2) & 0x3FFFFFF) /* b the second veneer: goes on at w15 */};
    memcpy(code + f->code_size, ret, sizeof ret);
    __builtin___clear_cache((char *)code, (char *)code + f->code_size + RET);
    if (mprotect(code, len, PROT_READ | PROT_EXEC)) { munmap(code, len); return -1; }
    uint32_t *table = calloc((f->table_n + 0x3FFF) & ~0x3FFFu, 4);   /* whole 64 KB pages of guest code: the index hands out pages */
    if (!table) { munmap(code, len); return -1; }
    memcpy(table, f->table, 4 * (size_t)f->table_n);
    m->name = name; m->base = base; m->code_lo = f->code_lo; m->code = code; m->code_size = f->code_size;
    m->table = table; m->table_n = f->table_n;
    if (!m->size) m->size = f->code_lo + 4 * f->table_n;
    if (!((base + f->code_lo) & 0xFFFF))   /* (else a32_run's own lookup serves it) */
        for (uint32_t k = 0; k < f->table_n; k += 0x4000) a32_index[((base + f->code_lo) >> 16) + (k >> 14)] = (a32_page){table + k, code};
    return 0;
}

int a32_module_ret(a32_module *m, uint32_t off) {
    uint32_t k = (off - m->code_lo) / 4;
    if (off < m->code_lo || (off & 3) || k >= m->table_n || !m->table[k] || m->table[k] & THUMB_ENTRY) return -1;
    uint32_t at = m->table[k], b = 0x14000000u | (((uint32_t)(m->code_size - at) >> 2) & 0x3FFFFFF);
    if (m->code_size - at >= 1u << 27 || mprotect(m->code, MAP_LEN(m->code_size), PROT_READ | PROT_WRITE)) return -1;
    memcpy(m->code + at, &b, 4);
    __builtin___clear_cache((char *)m->code + at, (char *)m->code + at + 4);
    return mprotect(m->code, MAP_LEN(m->code_size), PROT_READ | PROT_EXEC) ? -1 : 0;
}

a32_module *a32_module_of(a32_rt *rt, uint32_t a) {
    for (int i = 0; i < rt->n_mods; i++) {
        a32_module *m = &rt->mods[i];
        if (a - m->base < m->size) return m;
    }
    return NULL;
}

uint32_t a32_guest_pc_of(a32_rt *rt, const void *host_pc, a32_module **m) {
    for (int i = 0; i < rt->n_mods; i++) {
        a32_module *mod = &rt->mods[i];
        uintptr_t off = (uintptr_t)host_pc - (uintptr_t)mod->code;
        if ((uintptr_t)host_pc < (uintptr_t)mod->code || off >= mod->code_size) continue;
        uint32_t best = 0, at = 0;   /* translations are not in guest order: the largest offset at or below off */
        for (uint32_t k = 0; k < mod->table_n; k++)
            { uint32_t h = mod->table[k] & ~THUMB_ENTRY; if (h && h <= off && h >= best) { best = h; at = k; } }
        if (!best) continue;
        if (m) *m = mod;
        return mod->base + mod->code_lo + 4 * at;
    }
    return 0;
}

static const void *lookup(a32_rt *rt, uint32_t pc) {
    for (int i = 0; i < rt->n_mods; i++) {
        a32_module *m = &rt->mods[i];
        uint32_t k = (pc - m->base - m->code_lo) / 4;
        if (pc - m->base - m->code_lo < 4 * m->table_n) {
            uint32_t h = m->table[k];
            return h && (h >> 31) == (pc & 1) ? m->code + (h & ~THUMB_ENTRY) : NULL;
        }
    }
    return NULL;
}

const char *a32_stop_name(int s) {
    static const char *n[] = {"RETURN", "BRIDGE", "SVC_UNHANDLED", "MISS", "UNDEF", "THUMB", "BKPT"};
    return s >= 0 && s < (int)(sizeof n / sizeof *n) ? n[s] : "?";
}

int a32_run(a32_rt *rt, a32_ctx *c, uint32_t pc) {
    for (;;) {
        c->next_pc = pc;
        if (pc == rt->stop_pc) return A32_STOP_RETURN;
        if (pc - rt->bridge_lo < rt->bridge_hi - rt->bridge_lo) {
            if (!a32_host_bridge(c, (pc - rt->bridge_lo) / 4)) return A32_STOP_BRIDGE;
            pc = c->next_pc; continue;
        }
        const void *host = lookup(rt, pc);
        if (!host && pc & 1) return A32_STOP_THUMB;
        if (!host) {
            if (!a32_host_miss(c, pc)) return A32_STOP_MISS;
            pc = c->next_pc; continue;
        }
        a32_enter(c, host);
        switch (c->exit_reason) {
        case A32_EXIT_LOOKUP: pc = c->next_pc; break;
        case A32_EXIT_SVC:
            if (!a32_host_svc(c, c->exit_arg)) return A32_STOP_SVC_UNHANDLED;
            pc = c->next_pc; break;
        case A32_EXIT_UNDEF:
            if (!a32_host_undef(c, c->exit_arg)) return A32_STOP_UNDEF;
            pc = c->next_pc; break;
        case A32_EXIT_THUMB: pc = c->next_pc; break;   /* the odd target stops THUMB at the top of the loop */
        case A32_EXIT_BKPT: return A32_STOP_BKPT;
        default: return A32_STOP_MISS;
        }
    }
}

uint32_t a32_call(a32_rt *rt, a32_ctx *c, uint32_t fn, int argc, const uint32_t *argv, int *stop) {
    for (int i = 0; i < argc && i < 4; i++) c->r[i] = argv[i];
    if (argc > 4) {   /* the rest on the guest stack, 8-aligned at the call */
        uint32_t sp = (c->r[13] - 4 * (uint32_t)(argc - 4)) & ~7u;
        for (int i = 4; i < argc; i++) *(volatile uint32_t *)(uintptr_t)(sp + 4 * (uint32_t)(i - 4)) = argv[i];
        c->r[13] = sp;
    }
    c->r[14] = rt->stop_pc;
    int s = a32_run(rt, c, fn);
    if (stop) *stop = s;
    return c->r[0];
}
