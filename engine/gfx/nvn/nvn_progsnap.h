// A program as nvnCommandBufferBindProgram saw it, copied for the BindProgram record (nvn_record.c), with the stage keys nvnProgramSetShaders made. NVN reads a program
// object only when it is bound: the game may finalize it, free it and reuse its memory as soon as the bind is recorded. The Vulkan replay runs on its own thread up
// to a frame behind the game, and it read the program object itself at its BindProgram record: Assassin's Creed Brotherhood finalized programs during play and its
// heap reused their memory before the replay got there, so the replay read a nonsense stage list (a NULL control section, then one at 0x4000000003) and crashed
// hashing it (keys_hash). The record now holds its own copy, as records with textures do (nvn_record.c tex_snap). Free of locks, so engine/host/tests/t_nvn_progsnap.c can check it
#pragma once
#include <stdlib.h>
#include <string.h>
#include "nvn_obj.h"

#define PROG_MAGIC MAGIC('P', 'R', 'O', 'G')        // nvnProgramInitialize
#define PROG_SNAP_MAGIC MAGIC('P', 'R', 'G', 'S')   // a copy a BindProgram record names
typedef struct { prog_t p; uint8_t key[6][8]; uint8_t ok; } prog_snap_t;   // ok: bit i = key[i] was made at SetShaders

// What the record binds: the copy s of the game's program p with the keys made at SetShaders (key may be NULL with ok 0: none made), or p itself when p is not an
// initialized program at record time (the replay checks it again: nvn_prog_is_program)
static inline const prog_t *nvn_prog_snap(prog_snap_t *s, const prog_t *p, const uint8_t (*key)[8], uint8_t ok) {
    if (!p || p->magic != PROG_MAGIC) return p;
    memcpy(&s->p, p, sizeof s->p); s->p.magic = PROG_SNAP_MAGIC;
    if (key) memcpy(s->key, key, sizeof s->key); else memset(s->key, 0, sizeof s->key);
    s->ok = key ? ok : 0;
    return &s->p;
}
// The key of stage st from a record's copy: 1 when the copy carries it; 0 when p is no copy or SetShaders did not make that key (prog_key then makes it as before)
static inline int nvn_prog_snap_key(const prog_t *p, unsigned st, uint8_t out[8]) {
    if (p->magic != PROG_SNAP_MAGIC || st >= p->nstage || st >= 6) return 0;
    const prog_snap_t *s = (const prog_snap_t *)p;
    if (!(s->ok >> st & 1)) return 0;
    memcpy(out, s->key[st], 8); return 1;
}
// The copy a BindProgram record names is the host's, not bytes of the record (nvn_record.c ps_bind): the record keeps the 16 bytes it had before the copy came. A game
// sizes a command buffer for what NVN writes: DRAGON QUEST XI S (Unreal Engine 4.18) gives the command buffer it builds its pipelines in a fixed block and asserts
// in its memory callback ("PSO CommandMemory OOM Event"), and with the copy in the record (192 bytes for 24) that block ran out before the title screen.
// One copy per program serial, found again at the next bind of that serial; a serial is new at every SetShaders, so a copy changes only when the keys come later
// (a program whose code was not placed at SetShaders) or the object is no longer what was copied: then the bind makes another, and records that name the old
// one still read it. Copies are never freed: a record may be replayed long after its program's finalize (a command handle the game calls every frame).
// nvn_prog_snap_same: whether the copy s is what a bind of p with these keys would make
static inline int nvn_prog_snap_same(const prog_snap_t *s, const prog_t *p, const uint8_t (*key)[8], uint8_t ok) {
    if (!key) ok = 0;
    if (s->p.magic != PROG_SNAP_MAGIC || s->p.serial != p->serial || s->p.nstage != p->nstage || s->ok != ok || memcmp(s->p.sd, p->sd, sizeof p->sd)) return 0;
    for (unsigned st = 0; st < 6; st++) if ((ok >> st & 1) && memcmp(s->key[st], key[st], 8)) return 0;
    return 1;
}
// The copies' storage: chunks that are never moved or freed, so a record's pointer stays good. NULL when memory is out (the caller then binds the object itself)
#define PROG_SNAP_CHUNK 256
typedef struct prog_snap_chunk { struct prog_snap_chunk *next; unsigned n; prog_snap_t s[PROG_SNAP_CHUNK]; } prog_snap_chunk;
static inline prog_snap_t *nvn_prog_snap_new(prog_snap_chunk **head) {
    if (!*head || (*head)->n == PROG_SNAP_CHUNK) { prog_snap_chunk *c = calloc(1, sizeof *c); if (!c) return NULL; c->next = *head; *head = c; }
    return &(*head)->s[(*head)->n++];
}
// Whether the replay may read p's stages: an initialized program object or a record's copy. Anything else is memory the game finalized or reused
static inline int nvn_prog_is_program(const prog_t *p) { return p && (p->magic == PROG_MAGIC || p->magic == PROG_SNAP_MAGIC); }
// A queue's own copy of a record's program (vka_dstate.pown; vka_dstate.c vka_state_op OP_BIND_PROGRAM). A record lives in the game's command memory, which the game
// reuses once the submission's fence has passed, while a queue's bindings last into later submissions that draw without binding again: so the queue binds a copy it
// owns. refs: the queue's n bindings; pool: npool > n slots, so one is always free (a slot no binding names). One copy per bind, shared by the stages that bind binds.
// p that is no record's copy (the program object itself, which a finalize unbinds, or NULL) is bound as it is
static inline const prog_t *nvn_prog_own(prog_snap_t *pool, unsigned npool, const prog_t *const *refs, unsigned n, const prog_t *p) {
    if (!p || p->magic != PROG_SNAP_MAGIC) return p;
    for (unsigned k = 0; k < npool; k++) {
        unsigned i = 0; while (i < n && refs[i] != &pool[k].p) i++;
        if (i == n) { memcpy(&pool[k], (const prog_snap_t *)p, sizeof pool[k]); return &pool[k].p; }
    }
    return p;   // (npool > n: not reached)
}
// A binding b of a queue state that was copied whole from one whose pool is from: the same slot in the copy's own pool to (vka_exec.c, after each struct copy)
static inline const prog_t *nvn_prog_moved(const prog_t *b, const prog_snap_t *from, prog_snap_t *to, unsigned npool) {
    uintptr_t a = (uintptr_t)b, lo = (uintptr_t)from, hi = (uintptr_t)(from + npool);
    return a >= lo && a < hi ? &to[(a - lo) / sizeof *from].p : b;
}
// Whether a queue's binding b goes when the program object fin is finalized (vka_exec.c prog_unbind): a binding of that object, or a record's copy of the serial the
// finalize retires (serial: fin's serial when fin owns its keys, nvn_pk_may_drop; 0 for a copy of the object, whose owner may still draw with the binding)
static inline int nvn_prog_bound_gone(const prog_t *b, const prog_t *fin, uint64_t serial) {
    return b && (b == fin || (serial && b->magic == PROG_SNAP_MAGIC && b->serial == serial));
}
