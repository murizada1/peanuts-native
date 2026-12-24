// The fence an object retired while a submission records may be destroyed after (vka.h vka_retire_fence; vka_exec.c, the rule OP_FENCE_SYNC uses): the fence of the
// submission being recorded, cur, reserved before it by the replay worker, or else last + 1, the one it takes at its commit. vka_fence_last() alone, last, is one
// submission early without the worker (DM_VK_WORKER=0): an image the recording submission still reads went when the one before it was done.
// Free of Vulkan: tested by engine/host/tests/t_android_retire.c
#ifndef VKA_RETIRE_H
#define VKA_RETIRE_H
#include <stdint.h>

static inline uint64_t vka_retire_at(uint64_t cur, uint64_t last) { return cur ? cur : last + 1; }
#endif
