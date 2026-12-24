/* What Horizon's kernel gives a 32-bit process, where it differs from the 64-bit host: the memory svcs and GetInfo's
   region ids over regions below 4 GB, the counter read the 32-bit SDK does with mrrc, ThreadLocalRegions in guest
   memory. Every other svc goes to the host's 64-bit handler through the AArch32 convention table (a32_svcabi.h). */
#pragma once
#include "a32_rt.h"
#include "a32_mem.h"

typedef struct a32_os {
    a32_rt *rt;
    uint32_t heap_lo, heap_max, heap_size;   /* heap region: reserved heap_max, committed heap_size (SetHeapSize) */
    uint32_t stack_lo, stack_size;           /* stack region (MapMemory destinations) */
    uint32_t alias_lo, alias_size;
    uint32_t tlr_lo, tlr_next, tlr_end;      /* ThreadLocalRegion pool */
    uint32_t tlr_free;                       /* the last one given back, its first word the one before it; 0: none */
    uint32_t mapped_n;
    struct { uint32_t dst, src, size; } mapped[256];   /* MapMemory'd ranges (stack region) */
} a32_os;

int a32_os_init(a32_os *os, a32_rt *rt, uint32_t heap_max, uint32_t stack_size, uint32_t alias_size);
/* serves svc #num from c's registers: 1 if served (results in c), 0 if neither the OS layer nor the host knows it */
int a32_os_svc(a32_os *os, a32_ctx *c, uint32_t num);
/* serves an instruction the translator left (the word at c->next_pc): 1 and c->next_pc advanced, or 0 */
int a32_os_undef(a32_os *os, a32_ctx *c, uint32_t word);
/* a new ThreadLocalRegion (0x200 bytes, zero) in guest memory: its address, 0 if the pool is full */
uint32_t a32_os_tlr_new(a32_os *os);
/* its thread has ended */
void a32_os_tlr_free(a32_os *os, uint32_t tlr);
