/* Exercise timer create, arm and disarm in both clock modes. Run the modes
 * in separate processes because the adapter selects its clock at first use. */
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "newer_abi.h"

typedef void (*timer_cb)(void *);

extern HANDLE HSF_ENGINE_SYMBOL(OsCreatePeriodicTimer)(
    UINT32, timer_cb, void *, void *, void *, void *);
extern void HSF_ENGINE_SYMBOL(OsDestroyPeriodicTimer)(HANDLE);
extern int HSF_ENGINE_SYMBOL(OsSetPeriodicTimer)(HANDLE, UINT32);
extern void newer_time_advance(UINT32);

static atomic_int callbacks;
static void callback(void *ref)
{
    (void)ref;
    atomic_fetch_add_explicit(&callbacks, 1, memory_order_relaxed);
}

static int fail(const char *what)
{
    fprintf(stderr, "newer timer: %s\n", what);
    return 1;
}

static int check_wall_clock(void)
{
    atomic_store(&callbacks, 0);
    HANDLE idle = HSF_ENGINE_SYMBOL(OsCreatePeriodicTimer)(
        0, callback, NULL, NULL, NULL, NULL);
    if (!idle) return fail("zero-delay create failed");
    if (HSF_ENGINE_SYMBOL(OsSetPeriodicTimer)(idle, 0) != 1)
        return fail("unchanged zero-delay timer returned failure");
    usleep(40000);
    if (atomic_load(&callbacks) != 0)
        return fail("zero-delay timer fired while disarmed");
    if (HSF_ENGINE_SYMBOL(OsSetPeriodicTimer)(idle, 10) != 1)
        return fail("arming timer returned failure");
    usleep(35000);
    if (atomic_load(&callbacks) == 0)
        return fail("armed timer did not fire");
    if (HSF_ENGINE_SYMBOL(OsSetPeriodicTimer)(idle, 0) != 0)
        return fail("disarming timer returned success");
    int stopped = atomic_load(&callbacks);
    usleep(35000);
    if (atomic_load(&callbacks) != stopped)
        return fail("disarmed timer continued firing");
    HSF_ENGINE_SYMBOL(OsDestroyPeriodicTimer)(idle);

    atomic_store(&callbacks, 0);
    HANDLE periodic = HSF_ENGINE_SYMBOL(OsCreatePeriodicTimer)(
        20, callback, NULL, NULL, NULL, NULL);
    if (!periodic) return fail("periodic create failed");
    usleep(5000);
    if (atomic_load(&callbacks) == 0)
        return fail("first periodic callback was not immediate");
    HSF_ENGINE_SYMBOL(OsDestroyPeriodicTimer)(periodic);
    return 0;
}

/* A timer due at 10 ms remains idle in wall time, then fires after 16 ms
 * of audio arrives (two 128-sample blocks at 16 kHz). */
static int check_sample_clock(void)
{
    atomic_store(&callbacks, 0);
    HANDLE sample = HSF_ENGINE_SYMBOL(OsCreatePeriodicTimer)(
        0, callback, NULL, NULL, NULL, NULL);
    if (!sample) return fail("sample-clock create failed");
    if (HSF_ENGINE_SYMBOL(OsSetPeriodicTimer)(sample, 10) != 1)
        return fail("sample-clock arm failed");
    usleep(15000);
    if (atomic_load(&callbacks) != 0)
        return fail("sample clock fired without samples");
    newer_time_advance(128);
    newer_time_advance(128);
    usleep(15000);
    if (atomic_load(&callbacks) == 0)
        return fail("sample clock did not fire after samples");
    HSF_ENGINE_SYMBOL(OsDestroyPeriodicTimer)(sample);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc != 2 || (strcmp(argv[1], "wall") && strcmp(argv[1], "sample"))) {
        fprintf(stderr, "usage: %s wall|sample\n", argv[0]);
        return 2;
    }
    if (setenv("HSF_TIMER_CLOCK", argv[1], 1) ||
        unsetenv("HSF_TIMER_MODEL") || unsetenv("HSF_WORKER_MIN_MS")) {
        perror("newer timer test environment");
        return 1;
    }
    int rc = !strcmp(argv[1], "sample") ? check_sample_clock() : check_wall_clock();
    if (!rc) printf("newer timer %s-clock checks passed\n", argv[1]);
    return rc;
}
