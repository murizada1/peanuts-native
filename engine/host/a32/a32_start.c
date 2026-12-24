/* See a32_start.h. */
#define _GNU_SOURCE
#include <string.h>
#include <sys/mman.h>
#include "a32_start.h"
#include "a32_load.h"

static uint32_t g_argc, g_argv;

int a32_main_thread(a32_os *os, a32_ctx *c, uint32_t stack_size, int argc, const char *const *argv) {
    if (stack_size > os->stack_size / 2 || a32_mem_commit(os->stack_lo, stack_size, PROT_READ | PROT_WRITE)) return -1;
    os->mapped[os->mapped_n].dst = os->stack_lo; os->mapped[os->mapped_n].src = 0; os->mapped[os->mapped_n].size = stack_size; os->mapped_n++;
    memset(c, 0, sizeof *c);
    c->r[13] = os->stack_lo + stack_size;
    if (!(c->tpidruro = a32_os_tlr_new(os))) return -1;
    uint32_t area = a32_mem_reserve(0x10000, 0x10000);   /* the argument area: the pointer array, then the strings */
    if (!area || a32_mem_commit(area, 0x10000, PROT_READ | PROT_WRITE) || argc > 64) return -1;
    uint32_t *vec = (uint32_t *)(uintptr_t)area, at = area + 4 * 65;
    for (int i = 0; i < argc; i++) {
        size_t n = strlen(argv[i]) + 1;
        if (at + n > area + 0x10000) return -1;
        memcpy((void *)(uintptr_t)at, argv[i], n); vec[i] = at; at += (uint32_t)n;
    }
    vec[argc] = 0;
    g_argc = (uint32_t)argc; g_argv = area;
    return 0;
}

static int call(a32_os *os, a32_ctx *c, const char *sym, int argc, const uint32_t *argv, const char **step) {
    *step = sym;
    uint32_t fn = a32_sym(os->rt, sym);
    if (!fn) { a32_host_log("a32: no symbol %s", sym); return A32_STOP_MISS; }
    a32_host_log("a32: >>> %s", sym);
    uint32_t sp = c->r[13];
    int stop;
    a32_call(os->rt, c, fn, argc, argv, &stop);
    if (stop == A32_STOP_RETURN) c->r[13] = sp;
    return stop;
}

int a32_start(a32_os *os, a32_ctx *c, uint32_t hmain, const char **step) {
    uint32_t init[2] = {hmain, 0}, argc[1] = {g_argc}, argv[1] = {g_argv};
    int s;
    if ((s = call(os, c, "_init_libc0", 0, NULL, step))) return s;
    if ((s = call(os, c, "nnosInitialize", 2, init, step))) return s;
    if ((s = call(os, c, "_init_libc1", 0, NULL, step))) return s;
    if ((s = call(os, c, "nninitInitializeSdkModule", 0, NULL, step))) return s;
    if ((s = call(os, c, "_ZN2nn2os11SetHostArgcEi", 1, argc, step))) return s;
    if ((s = call(os, c, "_ZN2nn2os11SetHostArgvEPPc", 1, argv, step))) return s;
    if ((s = call(os, c, "nninitStartup", 0, NULL, step))) return s;
    if ((s = call(os, c, "_init_libc2", 0, NULL, step))) return s;
    for (int i = 0; i < os->rt->n_mods; i++) {   /* rtld's callback B: each module's DT_INIT (global constructors) */
        a32_module *m = &os->rt->mods[i];
        if (!m->init) continue;
        *step = "DT_INIT";
        a32_host_log("a32: >>> DT_INIT of %s", m->name);
        a32_call(os->rt, c, m->init, 0, NULL, &s);
        if (s) return s;
    }
    uint32_t both[2] = {g_argc, g_argv};
    if ((s = call(os, c, "nnMain", 2, both, step))) return s;   /* as main.c's: Horizon gives it the arguments */
    return A32_STOP_RETURN;
}
