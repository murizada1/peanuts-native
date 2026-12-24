/* The 32-bit bridge: a guest call of a function the host replaces (a bridge slot, a32_rt.h) made as the 64-bit host function's call. The guest's
   parameters are read from its 32-bit mangled name, the host's from its HLE_FORCE declaration (packer/a32/hostsigs.py's kinds); a32_bridge_call
   takes the arguments from the guest's registers and stack (AAPCS32 with VFP arguments, as the Switch's 32-bit code is built), places them as AAPCS64
   wants them and puts the result back. Guest memory is below 4 GB of the same process, so a guest pointer is the host's pointer as it is; where the host
   writes 8 bytes the guest has 4 for (a size_t * or a void ** out-parameter), the value goes through a temporary. */
#pragma once
#include "a32_ctx.h"

/* the guest's parameters from a 32-bit mangled name (Itanium C++ ABI), one letter each into out:
     w a 32-bit or smaller unsigned integer   W a signed one   x a 64-bit integer   f float   d double (or long double)
     p a pointer or reference                 n a pointer to a 32-bit integer      o a pointer to a pointer
     c a class by value                       . the ... of a variadic function      ? anything else (a template parameter, a pointer to member)
   → their number; -2 for a name that is not mangled (a C function), -1 for one this reader does not follow */
int a32_guest_params(const char *name, char *out, int max);

#define A32_BRIDGE_MAX 16
typedef struct {
    void *fn;                                   /* the host function */
    char ret;                                   /* its return kind (hostsigs.py) */
    uint8_t ret_size;                           /* Y: the struct's bytes */
    int n;                                      /* parameters */
    char host[A32_BRIDGE_MAX + 1];              /* their host kinds (hostsigs.py) */
    char guest[A32_BRIDGE_MAX + 1];             /* their guest kinds (a32_guest_params; for a C name, from the host's) */
} a32_bridge;

/* the plan of a call of fn (host kinds ret and params) for the guest name name32 → NULL, or why it cannot be made (a parameter of an unknown kind, more
   parameters than the guest's name has with this, a variadic function). A host function that declares fewer leaves the rest unread, as it does for a
   64-bit game */
const char *a32_bridge_plan(a32_bridge *b, const char *name32, const char *ret, const char *params, void *fn);
/* the call with c's arguments; c->next_pc = the guest's return address (lr) → NULL, or why it stopped (a pointer above 4 GB the host returned or wrote) */
const char *a32_bridge_call(const a32_bridge *b, a32_ctx *c);

/* the host call (a32_hostcall.S): x0..x8 from x, d0..d7 from v, n 8-byte stack slots from stack; out[0] = x0, out[1] = d0, out[2] = x1 */
/* stand-ins: host pointers above 4 GB (objects a 32-bit game only hands back) given to the guest as tokens in [lo, lo + size), an inaccessible
   range below 4 GB; a token the guest passes as a pointer becomes the host pointer again. Without it such a pointer is refused. 0 = done */
int a32_proxy_init(uint32_t lo, uint32_t size);
/* the host pointer a token stands for; any other value itself */
uint64_t a32_proxy_host(uint32_t w);
/* a host pointer as the guest holds it: itself below 4 GB, else its stand-in (made the first time); 0 when there is no room for one */
int a32_proxy_guest(uint64_t h, uint32_t *w);
/* The host calling a game's function (name: its mangled name): the host's argument registers x as the game's words a. A pointer parameter above 4 GB becomes its
   stand-in (a32_proxy_guest); any other value, and every one of a name the bridge does not read, keeps its low word. 0, or why it cannot be passed */
/* where a 64-bit mangled name has a long (m, l) that a 32-bit spelling may narrow: never inside an identifier, a substitution S<id>_ or a template parameter T<id>_; the count (at most max) */
int a32_narrow_positions(const char *n64, int *pos, int max);
const char *a32_thunk_args(const char *name, const uint64_t *x, uint32_t a[8]);
/* a guest function the host will call (a parameter of kind F) → a host-callable function (the app's thunk), NULL if none can be made */
void a32_bridge_set_fn_hook(void *(*hook)(uint32_t guest_fn));

/* thunks (a32_hostcall.S): A32_THUNKS host-callable functions; thunk i calls a32_thunk_call(i, x0..x7) and returns its value. The host's
   a32_thunk_call runs the guest function it gave thunk i (a host function pointer to a 32-bit game's function: guest_sym) */
#define A32_THUNKS 256
void *a32_thunk(int i);   /* NULL past the last */
uint64_t a32_thunk_call(uint64_t i, const uint64_t *x);
/* the guest function thunk i runs (the app's), so that a thunk the host hands back to the game is that function again; without the hook it gets a stand-in, as any host pointer */
void a32_bridge_set_thunk_guest(uint32_t (*hook)(int i));

void a32_hostcall(void *fn, const uint64_t *x, const uint64_t *v, const uint64_t *stack, uint64_t n, uint64_t *out);
