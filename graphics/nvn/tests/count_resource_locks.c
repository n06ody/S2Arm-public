// Count real acquisitions of the resource registry lock by the calling thread.
#include <pthread.h>

_Thread_local unsigned test_resource_locks;
_Thread_local unsigned test_resource_unlocks_until_update;
_Thread_local void (*test_resource_update)(void);
static int count_lock(pthread_mutex_t *lock);
static int count_unlock(pthread_mutex_t *lock);

#define pthread_mutex_lock count_lock
#define pthread_mutex_unlock count_unlock
#include "../replay/rp_res.c"
#undef pthread_mutex_lock
#undef pthread_mutex_unlock

static int count_lock(pthread_mutex_t *lock) {
    if (lock == &g_rmu) test_resource_locks++;
    return pthread_mutex_lock(lock);
}

static int count_unlock(pthread_mutex_t *lock) {
    int result = pthread_mutex_unlock(lock);
    if (!result && lock == &g_rmu && test_resource_unlocks_until_update && !--test_resource_unlocks_until_update)
        test_resource_update();
    return result;
}
