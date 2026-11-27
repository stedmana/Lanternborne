/* Linux pthread-backed opaque PS4 mutex handles. No guest threads yet. */
#define _GNU_SOURCE
#include "runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <pthread.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <sys/syscall.h>
typedef struct { int type; } GuestAttr;
/* type: the PS4 mutex type (1 errorcheck, 2 recursive, 3 normal, 4 adaptive). For recursive mutexes the runtime
 * also keeps the owner (host tid) and the hold depth, written only by the thread holding `native`: a condition
 * wait on a recursive mutex held N deep must release all N levels (host pthread_cond_wait releases one, so the
 * waiter would sleep holding the mutex and its signaller could never take it) and take all N back after. */
typedef struct { pthread_mutex_t native; int type; pid_t owner; uint32_t depth; } GuestMutex;
enum { MUTEX_RECURSIVE = 2 };
static pid_t self_tid(void) {
    static __thread pid_t tid;
    if (!tid) tid = (pid_t)syscall(SYS_gettid);
    return tid;
}
/* After a successful host lock (lock, trylock, timedlock) of `m` by this thread. */
static void note_locked(GuestMutex *m) {
    if (m->type != MUTEX_RECURSIVE) return;
    const pid_t self = self_tid();
    /* owner is self only if this thread already held it: a full release clears it before unlocking. */
    if (__atomic_load_n(&m->owner, __ATOMIC_RELAXED) == self) ++m->depth;
    else { __atomic_store_n(&m->owner, self, __ATOMIC_RELAXED); m->depth = 1; }
}
/* Before this thread unlocks `m` once. A recursive mutex this thread does not hold is left alone: the host
 * unlock fails with EPERM. */
static void note_unlocking(GuestMutex *m) {
    if (m->type != MUTEX_RECURSIVE || __atomic_load_n(&m->owner, __ATOMIC_RELAXED) != self_tid()) return;
    if (!--m->depth) __atomic_store_n(&m->owner, 0, __ATOMIC_RELAXED);
}
/* Lock statistics. Every guest thread locks many times per frame, so the per-operation counters are kept only
 * while the wait profiler is on (BB_WAIT_PROFILE=1): one counter written by every thread bounces its cache
 * line between the CPU clusters (and plain ++ from many threads lost counts anyway). Creations are rare and
 * always counted. All are relaxed atomics. */
static size_t created, locks, unlocks;
#define COUNT_OP(counter) do { if (runtime_wait_profiling()) __atomic_fetch_add(&(counter), 1, __ATOMIC_RELAXED); } while (0)
static int32_t orbis_error(int e) {
    if (!e) return 0;
    unsigned code;
    switch (e) {
    case EPERM: code=1; break;
    case ENOMEM: code=12; break;
    case EBUSY: code=16; break;
    case EINVAL: code=22; break;
    case EAGAIN: code=35; break;
    case EDEADLK: code=11; break;
    default: fprintf(stderr, "STOP: unmapped host pthread error %d\n", e); exit(21);
    }
    return (int32_t)(UINT32_C(0x80020000) | code);
}
static ABI int32_t attr_init(GuestAttr **out) {
    if (!out) return orbis_error(EINVAL);
    GuestAttr *attr = malloc(sizeof(*attr));
    if (!attr) return orbis_error(ENOMEM);
    attr->type = 1; *out = attr; return 0;
}
static ABI int32_t attr_type(GuestAttr **attr, int type) {
    if (!attr || !*attr || type < 1 || type > 4) return orbis_error(EINVAL);
    (*attr)->type = type; return 0;
}
/* Priority protocols need a PS4 scheduler; the value is validated and recorded only. */
static ABI int32_t attr_protocol(GuestAttr **attr, int protocol) {
    if (!attr || !*attr || protocol < 0 || protocol > 2) return orbis_error(EINVAL);
    return 0;
}
static ABI int32_t attr_destroy(GuestAttr **attr) {
    if (!attr || !*attr) return orbis_error(EINVAL);
    free(*attr); *attr = NULL; return 0;
}
static ABI int32_t mutex_init(GuestMutex **out, GuestAttr **attr, const char *name) {
    (void)name;
    if (!out || (attr && !*attr)) return orbis_error(EINVAL);
    int type = attr ? (*attr)->type : 1;
    if (type < 1 || type > 4) return orbis_error(EINVAL);
    GuestMutex *mutex = malloc(sizeof(*mutex));
    if (!mutex) return orbis_error(ENOMEM);
    pthread_mutexattr_t native_attr;
    int e = pthread_mutexattr_init(&native_attr);
    if (e) { free(mutex); return orbis_error(e); }
    int native_type = type == 2 ? PTHREAD_MUTEX_RECURSIVE : type == 3 ? PTHREAD_MUTEX_NORMAL : PTHREAD_MUTEX_ERRORCHECK;
    e = pthread_mutexattr_settype(&native_attr, native_type);
    if (!e) e = pthread_mutex_init(&mutex->native, &native_attr);
    pthread_mutexattr_destroy(&native_attr);
    if (e) { free(mutex); return orbis_error(e); }
    mutex->type = type; mutex->owner = 0; mutex->depth = 0;
    *out = mutex; __atomic_fetch_add(&created, 1, __ATOMIC_RELAXED); return 0;
}
static pthread_mutex_t static_init = PTHREAD_MUTEX_INITIALIZER;
/* Statically initialized handles (0/1) are created once, even under contention. */
static int32_t ensure_mutex(GuestMutex **mutex) {
    if (!mutex) return orbis_error(EINVAL);
    uintptr_t value = __atomic_load_n((uintptr_t *)mutex, __ATOMIC_ACQUIRE);
    if (value == 2) return orbis_error(EINVAL);
    if (value >= 2) return 0;
    pthread_mutex_lock(&static_init);
    int32_t e = 0;
    if ((uintptr_t)*mutex < 2) {
        GuestMutex *created_mutex = NULL;
        e = mutex_init(&created_mutex, NULL, NULL);
        if (!e) __atomic_store_n(mutex, created_mutex, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&static_init);
    return e;
}
static ABI int32_t mutex_lock(GuestMutex **mutex) {
    int32_t e = ensure_mutex(mutex);
    if (e) return e;
    int r = pthread_mutex_trylock(&(*mutex)->native);
    if (r == EBUSY) { /* contended: timed for the wait profile (BB_WAIT_PROFILE) */
        const int profile = runtime_wait_profiling();
        const uint64_t start = profile ? runtime_wait_clock() : 0;
        GuestMutex *m = *mutex;
        const int slot = runtime_block_begin(RUNTIME_BLOCK_MUTEX, (uintptr_t)m,
            m->type == MUTEX_RECURSIVE ? (uintptr_t)__atomic_load_n(&m->owner, __ATOMIC_RELAXED) : 0);
        r = pthread_mutex_lock(&m->native);
        runtime_block_end(slot);
        if (profile) runtime_wait_note(1, runtime_wait_clock() - start);
    }
    e = orbis_error(r);
    if (!e) { note_locked(*mutex); COUNT_OP(locks); }
    return e;
}
static ABI int32_t mutex_trylock(GuestMutex **mutex) {
    int32_t e = ensure_mutex(mutex);
    if (e) return e;
    e = orbis_error(pthread_mutex_trylock(&(*mutex)->native));
    if (!e) { note_locked(*mutex); COUNT_OP(locks); }
    return e;
}
static ABI int32_t mutex_unlock(GuestMutex **mutex) {
    if (!mutex || (uintptr_t)*mutex == 2) return orbis_error(EINVAL);
    if ((uintptr_t)*mutex < 2) return orbis_error(EPERM);
    note_unlocking(*mutex);
    int32_t e = orbis_error(pthread_mutex_unlock(&(*mutex)->native));
    if (!e) COUNT_OP(unlocks);
    return e;
}
static ABI int32_t mutex_destroy(GuestMutex **mutex) {
    if (!mutex || (uintptr_t)*mutex == 2) return orbis_error(EINVAL);
    if ((uintptr_t)*mutex < 2) return 0;
    int e = pthread_mutex_destroy(&(*mutex)->native);
    if (!e) { free(*mutex); *mutex = (GuestMutex *)(uintptr_t)2; }
    return orbis_error(e);
}
static int deadline_after(struct timespec *end, uint64_t usec) {
    if (clock_gettime(CLOCK_REALTIME, end)) return errno;
    uint64_t ns = (uint64_t)end->tv_nsec + (usec % 1000000) * 1000;
    end->tv_sec += (time_t)(usec / 1000000 + ns / 1000000000);
    end->tv_nsec = (long)(ns % 1000000000);
    return 0;
}
static int32_t timed_error(int e) { return e == ETIMEDOUT ? (int32_t)UINT32_C(0x8002003c) : orbis_error(e); }
static ABI int32_t mutex_timedlock(GuestMutex **mutex, uint32_t usec) {
    int32_t e = ensure_mutex(mutex);
    if (e) return e;
    struct timespec end;
    if (deadline_after(&end, usec)) return orbis_error(EINVAL);
    e = timed_error(pthread_mutex_timedlock(&(*mutex)->native, &end));
    if (!e) { note_locked(*mutex); COUNT_OP(locks); }
    return e;
}
/* Condition variables: opaque handles over host pthread_cond (CLOCK_REALTIME,
 * like FreeBSD's default), sharing the host mutex behind GuestMutex. */
/* waiters: threads inside a guest wait on this cond (counted always). BB_COND_SKIP_IDLE=1: a signal or broadcast that finds
 * none returns without the host call (bionic makes a futex syscall for every signal and broadcast, waiter or not).
 * Why that loses no wakeup: a waiter adds itself (seq_cst) before the host wait reads the cond's state, while it holds the
 * mutex. A signal that reads 0 is therefore ordered before that read of the state, so the host wait would not have
 * seen a host signal sent at that point either (it waits for a change after its own read): the waiter blocks in both cases.
 * A signaller that changed the predicate under the mutex is ordered after every waiter that checked it before, so it
 * sees their counts. */
typedef struct { pthread_cond_t native; uint32_t waiters; } GuestCond;
static size_t conds, waits, wakeups, skipped;
static int cond_skip_idle(void) {
    static int enabled=-1;
    int v=__atomic_load_n(&enabled,__ATOMIC_RELAXED);
    if (v<0) { const char *e=getenv("BB_COND_SKIP_IDLE"); v=e && *e && *e!='0'; __atomic_store_n(&enabled,v,__ATOMIC_RELAXED); }
    return v;
}
static ABI int32_t cond_init(GuestCond **out, void **attr, const char *name) {
    (void)attr; (void)name;
    if (!out) return orbis_error(EINVAL);
    GuestCond *c = malloc(sizeof(*c));
    if (!c) return orbis_error(ENOMEM);
    int e = pthread_cond_init(&c->native, NULL);
    if (e) { free(c); return orbis_error(e); }
    c->waiters = 0;
    *out = c; __atomic_fetch_add(&conds, 1, __ATOMIC_RELAXED); return 0;
}
/* Handles 0/1 are static initializers, 2 marks a destroyed cond (EINVAL, as on
 * FreeBSD). Each call reads the handle once: a guest thread may destroy the cond
 * while another still signals it (seen when a movie's player threads shut down). */
#define COND_DESTROYED ((GuestCond *)(uintptr_t)2)
static int32_t ensure_cond(GuestCond **cond, GuestCond **out) {
    if (!cond) return orbis_error(EINVAL);
    GuestCond *c = __atomic_load_n(cond, __ATOMIC_ACQUIRE);
    if (c == COND_DESTROYED) return orbis_error(EINVAL);
    if ((uintptr_t)c > 2) { *out = c; return 0; }
    pthread_mutex_lock(&static_init);
    int32_t e = 0;
    c = __atomic_load_n(cond, __ATOMIC_ACQUIRE);
    if (c == COND_DESTROYED) e = orbis_error(EINVAL);
    else if ((uintptr_t)c < 2) {
        e = cond_init(&c, NULL, NULL);
        if (!e) __atomic_store_n(cond, c, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&static_init);
    if (!e) *out = c;
    return e;
}
/* Destroyed conds are freed only after many later destroys, so a thread that read
 * the handle just before the destroy never touches freed memory. */
static GuestCond *retired[1024];
static size_t retired_next;
static ABI int32_t cond_destroy(GuestCond **cond) {
    if (!cond) return orbis_error(EINVAL);
    GuestCond *c = __atomic_exchange_n(cond, COND_DESTROYED, __ATOMIC_ACQ_REL);
    if (c == COND_DESTROYED) return orbis_error(EINVAL);
    if ((uintptr_t)c < 2) return 0;
    pthread_mutex_lock(&static_init);
    GuestCond *old = retired[retired_next];
    retired[retired_next] = c;
    retired_next = (retired_next + 1) % (sizeof(retired) / sizeof(retired[0]));
    pthread_mutex_unlock(&static_init);
    if (old) { pthread_cond_destroy(&old->native); free(old); }
    return 0;
}
/* The host wait (end NULL: no timeout). A recursive mutex is released fully for the wait (all but one level
 * here, the last by the host wait, atomically with the wait) and taken back to the same depth after; the host
 * wait returns holding one level in every case (also on timeout or error), so the depth is always restored.
 * Other types go straight to the host wait. */
static int host_cond_wait_counted(GuestCond *c, GuestMutex *m, const struct timespec *end);
static int host_cond_wait(GuestCond *c, GuestMutex *m, const struct timespec *end) {
    __atomic_add_fetch(&c->waiters, 1, __ATOMIC_SEQ_CST);
    const int e = host_cond_wait_counted(c, m, end);
    __atomic_sub_fetch(&c->waiters, 1, __ATOMIC_SEQ_CST);
    return e;
}
static int host_cond_wait_counted(GuestCond *c, GuestMutex *m, const struct timespec *end) {
    if (m->type != MUTEX_RECURSIVE)
        return end ? pthread_cond_timedwait(&c->native, &m->native, end) : pthread_cond_wait(&c->native, &m->native);
    const pid_t self = self_tid();
    if (__atomic_load_n(&m->owner, __ATOMIC_RELAXED) != self) return EPERM;
    const uint32_t depth = m->depth;
    /* Cleared while this thread still holds `native`: the next owner sets them after taking it. */
    __atomic_store_n(&m->owner, 0, __ATOMIC_RELAXED); m->depth = 0;
    for (uint32_t i = 1; i < depth; ++i) pthread_mutex_unlock(&m->native);
    const int e = end ? pthread_cond_timedwait(&c->native, &m->native, end) : pthread_cond_wait(&c->native, &m->native);
    /* Held once again; the extra levels are re-entries of this thread's own recursive lock (no blocking). */
    for (uint32_t i = 1; i < depth; ++i) pthread_mutex_lock(&m->native);
    __atomic_store_n(&m->owner, self, __ATOMIC_RELAXED); m->depth = depth;
    return e;
}
static ABI int32_t cond_wait(GuestCond **cond, GuestMutex **mutex) {
    GuestCond *c;
    int32_t e = ensure_cond(cond, &c);
    if (e) return e;
    if (!mutex || (uintptr_t)*mutex < 3) return orbis_error(EINVAL);
    COUNT_OP(waits);
    const int profile = runtime_wait_profiling();
    const uint64_t start = profile ? runtime_wait_clock() : 0;
    const int slot = runtime_block_begin(RUNTIME_BLOCK_COND, (uintptr_t)c, (uintptr_t)*mutex);
    const int e2 = host_cond_wait(c, *mutex, NULL);
    runtime_block_end(slot);
    if (profile) runtime_wait_note(0, runtime_wait_clock() - start);
    return orbis_error(e2);
}
static int32_t cond_wait_until(GuestCond **cond, GuestMutex **mutex, const struct timespec *end) {
    GuestCond *c;
    int32_t e = ensure_cond(cond, &c);
    if (e) return e;
    if (!mutex || (uintptr_t)*mutex < 3 || !end) return orbis_error(EINVAL);
    COUNT_OP(waits);
    const int profile = runtime_wait_profiling();
    const uint64_t start = profile ? runtime_wait_clock() : 0;
    const int e2 = host_cond_wait(c, *mutex, end);
    if (profile) runtime_wait_note(0, runtime_wait_clock() - start);
    return timed_error(e2);
}
static ABI int32_t cond_timedwait(GuestCond **cond, GuestMutex **mutex, uint32_t usec) {
    struct timespec end;
    if (deadline_after(&end, usec)) return orbis_error(EINVAL);
    return cond_wait_until(cond, mutex, &end);
}
static ABI int32_t cond_signal(GuestCond **cond) {
    GuestCond *c;
    int32_t e = ensure_cond(cond, &c);
    if (e) return e;
    if (cond_skip_idle() && !__atomic_load_n(&c->waiters, __ATOMIC_SEQ_CST)) { COUNT_OP(skipped); return 0; }
    COUNT_OP(wakeups); return orbis_error(pthread_cond_signal(&c->native));
}
static ABI int32_t cond_broadcast(GuestCond **cond) {
    GuestCond *c;
    int32_t e = ensure_cond(cond, &c);
    if (e) return e;
    if (cond_skip_idle() && !__atomic_load_n(&c->waiters, __ATOMIC_SEQ_CST)) { COUNT_OP(skipped); return 0; }
    COUNT_OP(wakeups); return orbis_error(pthread_cond_broadcast(&c->native));
}
/* PS4 struct timespec is {int64 sec, int64 nsec}, identical to Linux x86-64. */
typedef struct { int64_t sec, nsec; } GuestTimespec;
static ABI int32_t cond_abs_timedwait(GuestCond **cond, GuestMutex **mutex, const GuestTimespec *abs) {
    if (!abs || abs->nsec < 0 || abs->nsec >= 1000000000) return orbis_error(EINVAL);
    struct timespec end = {.tv_sec = (time_t)abs->sec, .tv_nsec = (long)abs->nsec};
    return cond_wait_until(cond, mutex, &end);
}
/* POSIX pthread APIs return positive guest errno values, unlike scePthread. */
static int32_t posix_result(int32_t result) { return result ? (int32_t)((uint32_t)result & 0xffff) : 0; }
static ABI int32_t posix_attr_init(GuestAttr **out) { return posix_result(attr_init(out)); }
static ABI int32_t posix_attr_type(GuestAttr **attr,int type) { return posix_result(attr_type(attr,type)); }
static ABI int32_t posix_attr_destroy(GuestAttr **attr) { return posix_result(attr_destroy(attr)); }
static ABI int32_t posix_mutex_init(GuestMutex **out,GuestAttr **attr) { return posix_result(mutex_init(out,attr,NULL)); }
static ABI int32_t posix_mutex_destroy(GuestMutex **m) { return posix_result(mutex_destroy(m)); }
static ABI int32_t posix_mutex_lock(GuestMutex **m) { return posix_result(mutex_lock(m)); }
static ABI int32_t posix_mutex_trylock(GuestMutex **m) { return posix_result(mutex_trylock(m)); }
static ABI int32_t posix_mutex_unlock(GuestMutex **m) { return posix_result(mutex_unlock(m)); }
static ABI int32_t posix_cond_init(GuestCond **c, void **a) { return posix_result(cond_init(c, a, NULL)); }
static ABI int32_t posix_cond_destroy(GuestCond **c) { return posix_result(cond_destroy(c)); }
static ABI int32_t posix_cond_wait(GuestCond **c, GuestMutex **m) { return posix_result(cond_wait(c, m)); }
static ABI int32_t posix_cond_timedwait(GuestCond **c, GuestMutex **m, const GuestTimespec *t) { return posix_result(cond_abs_timedwait(c, m, t)); }
static ABI int32_t posix_cond_signal(GuestCond **c) { return posix_result(cond_signal(c)); }
static ABI int32_t posix_cond_broadcast(GuestCond **c) { return posix_result(cond_broadcast(c)); }
uintptr_t runtime_mutex_resolve(const char *name) {
    if (!strcmp(name,"0TyVk4MSLt0#I#J")) return (uintptr_t)posix_cond_init;
    if (!strcmp(name,"RXXqi4CtF8w#I#J")) return (uintptr_t)posix_cond_destroy;
    if (!strcmp(name,"Op8TBGY5KHg#I#J")) return (uintptr_t)posix_cond_wait;
    if (!strcmp(name,"27bAgiJmOh0#I#J")) return (uintptr_t)posix_cond_timedwait;
    if (!strcmp(name,"2MOy+rUfuhQ#I#J")) return (uintptr_t)posix_cond_signal;
    if (!strcmp(name,"mkx2fVhNMsg#I#J")) return (uintptr_t)posix_cond_broadcast;
    if (!strcmp(name,"2Tb92quprl0#p#J")) return (uintptr_t)cond_init;
    if (!strcmp(name,"g+PZd2hiacg#p#J")) return (uintptr_t)cond_destroy;
    if (!strcmp(name,"WKAXJ4XBPQ4#p#J")) return (uintptr_t)cond_wait;
    if (!strcmp(name,"BmMjYxmew1w#p#J")) return (uintptr_t)cond_timedwait;
    if (!strcmp(name,"kDh-NfxgMtE#p#J")) return (uintptr_t)cond_signal;
    if (!strcmp(name,"JGgj7Uvrl+A#p#J")) return (uintptr_t)cond_broadcast;
    if (!strcmp(name,"IafI2PxcPnQ#p#J")) return (uintptr_t)mutex_timedlock;
    if (!strcmp(name,"dQHWEsJtoE4#I#J")) return (uintptr_t)posix_attr_init;
    if (!strcmp(name,"mDmgMOGVUqg#I#J")) return (uintptr_t)posix_attr_type;
    if (!strcmp(name,"HF7lK46xzjY#I#J")) return (uintptr_t)posix_attr_destroy;
    if (!strcmp(name,"ttHNfU+qDBU#I#J")) return (uintptr_t)posix_mutex_init;
    if (!strcmp(name,"ltCfaGr2JGE#I#J")) return (uintptr_t)posix_mutex_destroy;
    if (!strcmp(name,"7H0iTOciTLo#I#J")) return (uintptr_t)posix_mutex_lock;
    if (!strcmp(name,"K-jXhbt2gn4#I#J")) return (uintptr_t)posix_mutex_trylock;
    if (!strcmp(name,"2Z+PpY6CaJg#I#J")) return (uintptr_t)posix_mutex_unlock;
    if (!strcmp(name, "F8bUHwAG284#p#J")) return (uintptr_t)attr_init;
    if (!strcmp(name, "iMp8QpE+XO4#p#J")) return (uintptr_t)attr_type;
    if (!strcmp(name, "smWEktiyyG0#p#J")) return (uintptr_t)attr_destroy;
    if (!strcmp(name, "1FGvU0i9saQ#p#J")) return (uintptr_t)attr_protocol;
    if (!strcmp(name, "cmo1RIYva9o#p#J")) return (uintptr_t)mutex_init;
    if (!strcmp(name, "9UK1vLZQft4#p#J")) return (uintptr_t)mutex_lock;
    if (!strcmp(name, "upoVrzMHFeE#p#J")) return (uintptr_t)mutex_trylock;
    if (!strcmp(name, "tn3VlD0hG60#p#J")) return (uintptr_t)mutex_unlock;
    if (!strcmp(name, "2Of0f+3mhhE#p#J")) return (uintptr_t)mutex_destroy;
    return 0;
}
void runtime_mutex_report(void) {
    printf("Runtime: mutexes created=%zu, locks=%zu, unlocks=%zu%s\n", __atomic_load_n(&created, __ATOMIC_RELAXED),
           __atomic_load_n(&locks, __ATOMIC_RELAXED), __atomic_load_n(&unlocks, __ATOMIC_RELAXED),
           runtime_wait_profiling() ? "" : " (lock operations are counted with BB_WAIT_PROFILE=1)");
    printf("Runtime: condition variables created=%zu, waits=%zu, wakeups=%zu, idle signals skipped=%zu (BB_COND_SKIP_IDLE %s)\n",
           __atomic_load_n(&conds, __ATOMIC_RELAXED), __atomic_load_n(&waits, __ATOMIC_RELAXED), __atomic_load_n(&wakeups, __ATOMIC_RELAXED),
           __atomic_load_n(&skipped, __ATOMIC_RELAXED), cond_skip_idle() ? "on" : "off");
}
#else
static ABI int32_t posix_cond_init(GuestCond **c, void **a) { return posix_result(cond_init(c, a, NULL)); }
static ABI int32_t posix_cond_destroy(GuestCond **c) { return posix_result(cond_destroy(c)); }
static ABI int32_t posix_cond_wait(GuestCond **c, GuestMutex **m) { return posix_result(cond_wait(c, m)); }
static ABI int32_t posix_cond_timedwait(GuestCond **c, GuestMutex **m, const GuestTimespec *t) { return posix_result(cond_abs_timedwait(c, m, t)); }
static ABI int32_t posix_cond_signal(GuestCond **c) { return posix_result(cond_signal(c)); }
static ABI int32_t posix_cond_broadcast(GuestCond **c) { return posix_result(cond_broadcast(c)); }
uintptr_t runtime_mutex_resolve(const char *name) {
    if (!strcmp(name,"0TyVk4MSLt0#I#J")) return (uintptr_t)posix_cond_init;
    if (!strcmp(name,"RXXqi4CtF8w#I#J")) return (uintptr_t)posix_cond_destroy;
    if (!strcmp(name,"Op8TBGY5KHg#I#J")) return (uintptr_t)posix_cond_wait;
    if (!strcmp(name,"27bAgiJmOh0#I#J")) return (uintptr_t)posix_cond_timedwait;
    if (!strcmp(name,"2MOy+rUfuhQ#I#J")) return (uintptr_t)posix_cond_signal;
    if (!strcmp(name,"mkx2fVhNMsg#I#J")) return (uintptr_t)posix_cond_broadcast;
    if (!strcmp(name,"2Tb92quprl0#p#J")) return (uintptr_t)cond_init;
    if (!strcmp(name,"g+PZd2hiacg#p#J")) return (uintptr_t)cond_destroy;
    if (!strcmp(name,"WKAXJ4XBPQ4#p#J")) return (uintptr_t)cond_wait;
    if (!strcmp(name,"BmMjYxmew1w#p#J")) return (uintptr_t)cond_timedwait;
    if (!strcmp(name,"kDh-NfxgMtE#p#J")) return (uintptr_t)cond_signal;
    if (!strcmp(name,"JGgj7Uvrl+A#p#J")) return (uintptr_t)cond_broadcast;
    if (!strcmp(name,"IafI2PxcPnQ#p#J")) return (uintptr_t)mutex_timedlock; (void)name; return 0; }
void runtime_mutex_report(void) { puts("Runtime: Windows mutex backend not implemented"); }
#endif
