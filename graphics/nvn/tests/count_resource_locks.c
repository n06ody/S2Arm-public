// Count real acquisitions of the resource registry lock by the calling thread.
#include <pthread.h>

_Thread_local unsigned test_resource_locks;
static int count_lock(pthread_mutex_t *lock);

#define pthread_mutex_lock count_lock
#include "../replay/rp_res.c"
#undef pthread_mutex_lock

static int count_lock(pthread_mutex_t *lock) {
    if (lock == &g_rmu) test_resource_locks++;
    return pthread_mutex_lock(lock);
}
