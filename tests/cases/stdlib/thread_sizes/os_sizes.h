/* The platform's own lock and condition-variable types, which
 * thread.mutex and thread.cond must have room for, and the thread attributes
 * spawn_with_options keeps in 8 u64s (Windows has none). */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN 1
#include <windows.h>
#define OS_MUTEX_BYTES ((long long)sizeof(SRWLOCK))
#define OS_MUTEX_ALIGN ((long long)_Alignof(SRWLOCK))
#define OS_COND_BYTES ((long long)sizeof(CONDITION_VARIABLE))
#define OS_COND_ALIGN ((long long)_Alignof(CONDITION_VARIABLE))
#define OS_ATTR_BYTES 0LL
#define OS_ATTR_ALIGN 1LL
#else
#include <pthread.h>
#define OS_MUTEX_BYTES ((long long)sizeof(pthread_mutex_t))
#define OS_MUTEX_ALIGN ((long long)_Alignof(pthread_mutex_t))
#define OS_COND_BYTES ((long long)sizeof(pthread_cond_t))
#define OS_COND_ALIGN ((long long)_Alignof(pthread_cond_t))
#define OS_ATTR_BYTES ((long long)sizeof(pthread_attr_t))
#define OS_ATTR_ALIGN ((long long)_Alignof(pthread_attr_t))
#endif
