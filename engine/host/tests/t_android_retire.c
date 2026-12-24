// The fence an object retired during recording is destroyed after (engine/gfx/vk_android/vka_retire.h; vka_exec.c vka_retire_fence): the recording submission's
// reserved fence when it has one, else the next one, never the last one reserved
#include <stdio.h>
#include "../../gfx/vk_android/vka_retire.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

int main(void) {
    CHECK(vka_retire_at(0, 41) == 42, "no reserved fence (DM_VK_WORKER=0): %llu, want 42", (unsigned long long)vka_retire_at(0, 41));
    CHECK(vka_retire_at(0, 0) == 1, "no fence yet: %llu, want 1", (unsigned long long)vka_retire_at(0, 0));
    CHECK(vka_retire_at(37, 41) == 37, "reserved fence 37 with later ones reserved: %llu, want 37", (unsigned long long)vka_retire_at(37, 41));
    CHECK(vka_retire_at(42, 42) == 42, "reserved fence is the last one: %llu, want 42", (unsigned long long)vka_retire_at(42, 42));
    if (fails) { printf("t_android_retire: %d failed\n", fails); return 1; }
    printf("t_android_retire: ok\n");
    return 0;
}
