#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

typedef void *HANDLE;
typedef unsigned UINT32;
typedef void (*timer_cb)(void *);

extern HANDLE cnxthsf_7800205full_OsCreatePeriodicTimer(
    UINT32, timer_cb, void *, void *, void *, void *);
extern void cnxthsf_7800205full_OsDestroyPeriodicTimer(HANDLE);
extern int cnxthsf_7800205full_OsSetPeriodicTimer(HANDLE, UINT32);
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

int main(void)
{
    atomic_store(&callbacks, 0);
    HANDLE idle = cnxthsf_7800205full_OsCreatePeriodicTimer(
        0, callback, NULL, NULL, NULL, NULL);
    if (!idle) return fail("zero-delay create failed");
    if (cnxthsf_7800205full_OsSetPeriodicTimer(idle, 0) != 1)
        return fail("unchanged zero-delay timer returned failure");
    usleep(40000);
    if (atomic_load(&callbacks) != 0)
        return fail("zero-delay timer fired while disarmed");
    if (cnxthsf_7800205full_OsSetPeriodicTimer(idle, 10) != 1)
        return fail("arming timer returned failure");
    usleep(35000);
    if (atomic_load(&callbacks) == 0)
        return fail("armed timer did not fire");
    if (cnxthsf_7800205full_OsSetPeriodicTimer(idle, 0) != 0)
        return fail("disarming timer returned success");
    int stopped = atomic_load(&callbacks);
    usleep(35000);
    if (atomic_load(&callbacks) != stopped)
        return fail("disarmed timer continued firing");
    cnxthsf_7800205full_OsDestroyPeriodicTimer(idle);

    atomic_store(&callbacks, 0);
    HANDLE periodic = cnxthsf_7800205full_OsCreatePeriodicTimer(
        20, callback, NULL, NULL, NULL, NULL);
    if (!periodic) return fail("periodic create failed");
    usleep(5000);
    if (atomic_load(&callbacks) == 0)
        return fail("first periodic callback was not immediate");
    cnxthsf_7800205full_OsDestroyPeriodicTimer(periodic);

    setenv("HSF_TIMER_CLOCK", "sample", 1);
    atomic_store(&callbacks, 0);
    HANDLE sample = cnxthsf_7800205full_OsCreatePeriodicTimer(
        0, callback, NULL, NULL, NULL, NULL);
    if (!sample) return fail("sample-clock create failed");
    if (cnxthsf_7800205full_OsSetPeriodicTimer(sample, 10) != 1)
        return fail("sample-clock arm failed");
    usleep(15000);
    if (atomic_load(&callbacks) != 0)
        return fail("sample clock fired without samples");
    newer_time_advance(128);
    newer_time_advance(128);
    usleep(15000);
    if (atomic_load(&callbacks) == 0)
        return fail("sample clock did not fire after samples");
    cnxthsf_7800205full_OsDestroyPeriodicTimer(sample);
    puts("newer timer checks passed");
    return 0;
}
