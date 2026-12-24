/* Guest regions of a 32-bit game: free ranges below 4 GB of the running process (from /proc/self/maps), reserved
   with MAP_FIXED_NOREPLACE so nothing already there is touched. Guest address == host address. */
#pragma once
#include <stdint.h>

#define A32_MEM_FLOOR 0x01000000u   /* never below 16 MB */

typedef struct a32_gap { uint32_t lo, hi; } a32_gap;
/* the free ranges below 4 GB, largest first; returns how many (at most max) */
int a32_mem_gaps(a32_gap *out, int max);
/* reserves size bytes (no access, no memory committed) aligned to align in the smallest range that fits (the largest stays whole for the heap); 0 if none */
uint32_t a32_mem_reserve(uint32_t size, uint32_t align);
/* Android's runtime keeps one page without access here for its own debugging ("Sentinel fault page", Runtime::Init) and runs on without it when the address is taken.
   It cuts the largest free range below 4 GB in two. Given back if it is that page: 1, else 0 */
#define A32_ART_SENTINEL 0xEBAD6000u
int a32_mem_drop_sentinel(void);
/* Android's runtime reserves its "free list large object space" (512 MB on phones whose dalvik.vm.heapsize is 512m) and fills it from the bottom. Takes its upper size bytes when
   the largest free range below 4 GB starts where it ends, nothing in that part was ever touched and at least as much stays for the runtime: 1, else 0 */
int a32_mem_take_los(uint32_t size);
/* A stack of size bytes for a thread that runs the game's code, a guard below it: one whose thread has ended, else new memory; NULL if there is no room */
void *a32_stack_new(uint32_t size);
/* The calling thread runs on such a stack and is about to end (its last use of these functions): the stack is given out again once the kernel no longer knows the thread */
void a32_stack_leave(void);
/* gives a reserved range the access prot (PROT_*); 0 on success */
int a32_mem_commit(uint32_t addr, uint32_t size, int prot);
