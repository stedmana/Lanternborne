/* Kernel semaphores: 32-bit IDs, counted tokens and FIFO waiters.
 * Priority-ordered semaphores are approximated by FIFO order. */
#define _GNU_SOURCE
#include "runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <pthread.h>
#include <errno.h>
#include <limits.h>
#include <time.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <linux/futex.h>
#define ERR(n) ((int32_t)(UINT32_C(0x80020000)|(n)))
/* Switches (read once, fixed for the process; each defaults to the old behaviour):
 *  BB_SEMA_WAKE_AFTER_UNLOCK=1  a waiter sleeps on a futex word of its own thread instead of a condition variable, and a
 *                               signal (or cancel/delete) wakes it after releasing the semaphore lock. Before, the signaller
 *                               woke it while holding the lock, so the woken thread blocked on that lock at once and the
 *                               signaller's unlock had to wake it a second time (two futex syscalls and two switches).
 *  BB_SEMA_LOCK_PER_SEMA=1      each semaphore has its own lock (the id table has a read/write lock) instead of one lock for
 *                               all semaphores, so threads using different semaphores do not contend.
 *  BB_SEMA_SPIN_US=<us>         an untimed wait that finds too few tokens spins this long (lock released) before it blocks:
 *                               a signal that arrives within it needs no sleep and no wake syscall. 0 (default): no spin. */
typedef struct Waiter {
    int32_t need, result;
    int done;
    pthread_cond_t event;           /* condition-variable mode */
    uint32_t *word;                 /* futex mode: the waiting thread's wake word */
    struct Waiter *next;
} Waiter;
typedef struct Sema {
    uint32_t id, attr;
    int32_t count, initial, maximum;
    unsigned active;                /* threads that still use this Sema without finding it by id (waiters, spinners) */
    int deleted;
    Waiter *first;
    struct Sema *next;
    pthread_mutex_t lock;           /* BB_SEMA_LOCK_PER_SEMA */
} Sema;
static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;       /* all semaphores (default); with per-semaphore locks: id allocation */
static pthread_rwlock_t table=PTHREAD_RWLOCK_INITIALIZER;    /* BB_SEMA_LOCK_PER_SEMA: the id table */
/* Live semaphores, chained by `next` in buckets by id. IDs are handed out in sequence, so id % BUCKETS spreads
 * them evenly: a wait or signal walks one short chain instead of every semaphore. */
enum { BUCKETS=1024 };
static Sema *buckets[BUCKETS];
static uint32_t next_id=1;
static size_t created, deleted, acquired, signaled, timed_out;   /* relaxed atomics */
#define COUNT(c) __atomic_fetch_add(&(c),1,__ATOMIC_RELAXED)
static Sema **bucket(uint32_t id) { return &buckets[id%BUCKETS]; }
static Sema *find(uint32_t id) {
    for (Sema *s=*bucket(id);s;s=s->next) if (s->id==id) return s;
    return NULL;
}
static int env_int(const char *name,int *cache) {
    int value=__atomic_load_n(cache,__ATOMIC_RELAXED);
    if (value<0) {
        const char *v=getenv(name);
        value=v && *v ? atoi(v) : 0;
        if (value<0) value=0;
        __atomic_store_n(cache,value,__ATOMIC_RELAXED);
    }
    return value;
}
/* BB_TRACE_SEMA (deadlock diagnosis): logs creations and blocking waits. Read once. */
static int trace_sema(void) {
    static int enabled=-1;
    int value=__atomic_load_n(&enabled,__ATOMIC_RELAXED);
    if (value<0) {
        const char *v=getenv("BB_TRACE_SEMA");
        value=v && *v && *v!='0';
        __atomic_store_n(&enabled,value,__ATOMIC_RELAXED);
    }
    return value;
}
static int wake_after_unlock(void) { static int c=-1; return env_int("BB_SEMA_WAKE_AFTER_UNLOCK",&c)!=0; }
static int per_sema(void) { static int c=-1; return env_int("BB_SEMA_LOCK_PER_SEMA",&c)!=0; }
static int spin_us(void) { static int c=-1; return env_int("BB_SEMA_SPIN_US",&c); }
static void host_check(int e) {
    if (e) { fprintf(stderr,"STOP: semaphore host error %d\n",e); exit(21); }
}
static uint64_t now_ns(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC,&t)) { perror("clock_gettime"); exit(1); }
    return (uint64_t)t.tv_sec*1000000000+(uint64_t)t.tv_nsec;
}
static pthread_mutex_t *lock_of(Sema *s) { return per_sema() ? &s->lock : &lock; }
/* Finds `id` and returns it with its lock held, or NULL (nothing held). Per-semaphore mode: the table's read lock is held
 * while the semaphore's lock is taken, so a delete (which unlinks under the write lock) cannot free it in between. */
static Sema *acquire(uint32_t id) {
    if (!per_sema()) {
        pthread_mutex_lock(&lock);
        Sema *s=find(id);
        if (!s) pthread_mutex_unlock(&lock);
        return s;
    }
    host_check(pthread_rwlock_rdlock(&table));
    Sema *s=find(id);
    if (s) pthread_mutex_lock(&s->lock);
    host_check(pthread_rwlock_unlock(&table));
    return s;
}
static void release(Sema *s) { pthread_mutex_unlock(lock_of(s)); }
static void free_sema(Sema *s) { if (per_sema()) pthread_mutex_destroy(&s->lock); free(s); }

/* ---- waking in futex mode (BB_SEMA_WAKE_AFTER_UNLOCK) ----
 * Each thread has one wake word; it waits on at most one semaphore at a time. The signaller, holding the semaphore lock,
 * marks the waiter done and bumps its word (the waiter cannot be gone: it reads `done` only under the same lock). After the
 * unlock it only issues FUTEX_WAKE on the word's address; a private FUTEX_WAKE reads no user memory, so a waiter that has
 * already returned (or a thread that has exited) is harmless: at worst a later wait of that thread wakes spuriously and
 * re-checks. The waiter reads its word under the lock before it sleeps, so any bump after that makes its futex wait return. */
static __thread uint32_t wake_word;
static long futex_call(uint32_t *addr,int op,uint32_t val,const struct timespec *t,uint32_t bits) {
    return syscall(SYS_futex,addr,op,val,t,NULL,bits);
}
typedef struct { uint32_t *words[32]; unsigned n; } WakeList;
/* Under the lock: w is done. Condition-variable mode wakes it now; futex mode after the unlock (wake_flush). */
static void wake_waiter(Waiter *w,WakeList *l) {
    w->done=1;
    if (!wake_after_unlock()) { host_check(pthread_cond_signal(&w->event)); return; }
    __atomic_fetch_add(w->word,1,__ATOMIC_RELEASE);
    if (l->n<sizeof(l->words)/sizeof(l->words[0])) l->words[l->n++]=w->word;
    else futex_call(w->word,FUTEX_WAKE_PRIVATE,INT_MAX,NULL,0);   /* (a long list: this one now, still correct) */
}
static void wake_flush(WakeList *l) {
    for (unsigned i=0;i<l->n;++i) futex_call(l->words[i],FUTEX_WAKE_PRIVATE,INT_MAX,NULL,0);
    l->n=0;
}
static void cpu_relax(void) {
#if defined(__aarch64__)
    __asm__ volatile("isb" ::: "memory");
#elif defined(__x86_64__) || defined(__i386__)
    __asm__ volatile("pause" ::: "memory");
#endif
}

static ABI int32_t sem_create(uint32_t *out,const char *name,uint32_t attr,
                              int32_t initial,int32_t maximum,const void *options) {
    (void)name;
    if (!out || !name || attr>2 || initial<0 || maximum<=0 || initial>maximum) return ERR(22);
    if (options) { fputs("STOP: semaphore options are not implemented\n",stderr); exit(21); }
    Sema *s=calloc(1,sizeof(*s));
    if (!s) return ERR(12);
    if (per_sema()) host_check(pthread_mutex_init(&s->lock,NULL));
    pthread_mutex_lock(&lock);
    if (per_sema()) host_check(pthread_rwlock_wrlock(&table));
    if (next_id==UINT32_MAX) {
        if (per_sema()) host_check(pthread_rwlock_unlock(&table));
        pthread_mutex_unlock(&lock); free_sema(s); return ERR(28);
    }
    s->id=next_id++; s->attr=attr; s->count=s->initial=initial; s->maximum=maximum;
    Sema **head=bucket(s->id);
    s->next=*head; *head=s; *out=s->id; COUNT(created);
    if (trace_sema()) printf("Runtime: semaphore id=%u, attr=%u, initial=%d, max=%d\n",s->id,attr,initial,maximum);
    if (per_sema()) host_check(pthread_rwlock_unlock(&table));
    pthread_mutex_unlock(&lock);
    return 0;
}
/* s->count and s->deleted are written under the semaphore's lock; the spin (BB_SEMA_SPIN_US) reads them without it, so the
 * writes are atomic stores (relaxed: the spin only decides when to retake the lock and check again). */
static void set_count(Sema *s,int32_t v) { __atomic_store_n(&s->count,v,__ATOMIC_RELAXED); }
static int32_t wait_count(uint32_t id,int32_t need,uint32_t *timeout,int block) {
    Sema *s=acquire(id);
    if (!s) return ERR(3);
    int32_t result=0;
    if (need<=0 || need>s->maximum) result=ERR(22);
    else if (s->count>=need) { set_count(s,s->count-need); COUNT(acquired); }
    else if (!block) result=ERR(16);
    else if (timeout && !*timeout) { result=ERR(60); COUNT(timed_out); }
    else {
        const int spin=timeout ? 0 : spin_us();
        if (spin) {
            /* Spin with the lock released; `active` keeps the Sema alive (a delete unlinks it but leaves the free to us). */
            ++s->active;
            release(s);
            const uint64_t until=now_ns()+(uint64_t)spin*1000;
            for (unsigned i=1;;++i) {
                if (__atomic_load_n(&s->count,__ATOMIC_RELAXED)>=need || __atomic_load_n(&s->deleted,__ATOMIC_RELAXED)) break;
                cpu_relax();
                if (!(i&63) && now_ns()>=until) break;
            }
            pthread_mutex_lock(lock_of(s));
            --s->active;
            if (s->deleted) {
                /* deleted while we spun: the result a waiter woken by the delete gets */
                const int last=!s->active;
                release(s);
                if (last) free_sema(s);
                return ERR(13);
            }
            if (s->count>=need) { set_count(s,s->count-need); COUNT(acquired); release(s); return 0; }
        }
        /* Priority-ordered semaphores (attr 2) are served FIFO: there is no
           PS4 priority scheduler, host threads run at equal priority. */
        if (trace_sema()) fprintf(stderr,"Runtime: blocking wait on semaphore %u (need %d, count %d)\n",id,need,s->count); /* deadlock diagnosis */
        const int futex_mode=wake_after_unlock();
        Waiter w={.need=need};
        if (futex_mode) w.word=&wake_word;
        else {
            pthread_condattr_t attr;
            host_check(pthread_condattr_init(&attr));
            host_check(pthread_condattr_setclock(&attr,CLOCK_MONOTONIC));
            host_check(pthread_cond_init(&w.event,&attr));
            host_check(pthread_condattr_destroy(&attr));
        }
        Waiter **tail=&s->first;
        while (*tail) tail=&(*tail)->next;
        *tail=&w; ++s->active;
        const int profile=runtime_wait_profiling();
        const uint64_t wait_start=profile ? runtime_wait_clock() : 0;
        uint64_t deadline=timeout ? now_ns()+(uint64_t)*timeout*1000 : 0;
        struct timespec end={.tv_sec=(time_t)(deadline/1000000000),.tv_nsec=(long)(deadline%1000000000)};
        const int slot=timeout ? -1 : runtime_block_begin(RUNTIME_BLOCK_SEMA,id,(uintptr_t)need);
        while (!w.done) {
            int expired;
            if (futex_mode) {
                const uint32_t seq=__atomic_load_n(&wake_word,__ATOMIC_ACQUIRE);
                release(s);
                futex_call(&wake_word,FUTEX_WAIT_BITSET_PRIVATE,seq,timeout ? &end : NULL,FUTEX_BITSET_MATCH_ANY);
                pthread_mutex_lock(lock_of(s));
                expired=timeout && now_ns()>=deadline;
            } else {
                int e=timeout ? pthread_cond_timedwait(&w.event,lock_of(s),&end) : pthread_cond_wait(&w.event,lock_of(s));
                if (e!=ETIMEDOUT) host_check(e);
                expired=e==ETIMEDOUT;
            }
            if (expired && !w.done) {
                Waiter **p=&s->first;
                while (*p!=&w) p=&(*p)->next;
                *p=w.next; w.result=ERR(60); w.done=1; COUNT(timed_out);
            }
        }
        runtime_block_end(slot);
        if (profile) runtime_wait_note(2,runtime_wait_clock()-wait_start);
        result=w.result;
        if (!result) COUNT(acquired);
        if (timeout) {
            uint64_t now=now_ns();
            *timeout=result ? 0 : (uint32_t)(now>=deadline ? 0 : (deadline-now)/1000);
        }
        if (!futex_mode) host_check(pthread_cond_destroy(&w.event));
        if (!--s->active && s->deleted) { release(s); free_sema(s); return result; }
    }
    release(s);
    return result;
}
static ABI int32_t sem_wait(uint32_t id,int32_t need,uint32_t *timeout) { return wait_count(id,need,timeout,1); }
static ABI int32_t sem_poll(uint32_t id,int32_t need) { return wait_count(id,need,NULL,0); }
static ABI int32_t sem_signal(uint32_t id,int32_t count) {
    Sema *s=acquire(id);
    if (!s) return ERR(3);
    int32_t result=0;
    WakeList l={.n=0};
    if (count<=0 || count>s->maximum-s->count) result=ERR(22);
    else {
        set_count(s,s->count+count); COUNT(signaled);
        Waiter **p=&s->first;
        while (*p) {
            Waiter *w=*p;
            if (w->need>s->count) { p=&w->next; continue; }
            set_count(s,s->count-w->need); *p=w->next;
            wake_waiter(w,&l);
        }
    }
    release(s);
    wake_flush(&l);
    return result;
}
static int32_t wake_all(Sema *s,int32_t result,WakeList *l) {
    int32_t count=0;
    while (s->first) {
        Waiter *w=s->first; s->first=w->next;
        w->result=result; ++count;
        wake_waiter(w,l);
    }
    return count;
}
static ABI int32_t sem_cancel(uint32_t id,int32_t count,int32_t *waiters) {
    Sema *s=acquire(id);
    if (!s) return ERR(3);
    int32_t result=0;
    WakeList l={.n=0};
    if (count>s->maximum) result=ERR(22);
    else {
        int32_t n=wake_all(s,ERR(85),&l);
        if (waiters) *waiters=n;
        set_count(s,count<0 ? s->initial : count);
    }
    release(s);
    wake_flush(&l);
    return result;
}
static ABI int32_t sem_delete(uint32_t id) {
    WakeList l={.n=0};
    pthread_mutex_lock(&lock);
    if (per_sema()) host_check(pthread_rwlock_wrlock(&table));
    Sema **p=bucket(id);
    while (*p && (*p)->id!=id) p=&(*p)->next;
    if (!*p) {
        if (per_sema()) host_check(pthread_rwlock_unlock(&table));
        pthread_mutex_unlock(&lock); return ERR(3);
    }
    Sema *s=*p; *p=s->next;
    if (per_sema()) {
        /* unlinked under the write lock: nobody finds it any more; its users hold its lock now or are counted in `active` */
        host_check(pthread_rwlock_unlock(&table));
        pthread_mutex_unlock(&lock);
        pthread_mutex_lock(&s->lock);
    }
    __atomic_store_n(&s->deleted,1,__ATOMIC_RELAXED); COUNT(deleted);
    wake_all(s,ERR(13),&l);
    const int last=!s->active;
    pthread_mutex_unlock(lock_of(s));
    wake_flush(&l);
    if (last) free_sema(s);
    return 0;
}
/* Read-only test/diagnostic snapshot, not exposed to guest code. */
unsigned runtime_sema_waiters(uint32_t id) {
    Sema *s=acquire(id); unsigned n=0;
    if (!s) return 0;
    for (Waiter *w=s->first;w;w=w->next) ++n;
    release(s);
    return n;
}
uintptr_t runtime_sema_resolve(const char *name) {
    if (!strcmp(name,"188x57JYp0g#p#J")) return (uintptr_t)sem_create;
    if (!strcmp(name,"Zxa0VhQVTsk#p#J")) return (uintptr_t)sem_wait;
    if (!strcmp(name,"4czppHBiriw#p#J")) return (uintptr_t)sem_signal;
    if (!strcmp(name,"12wOHk8ywb0#p#J")) return (uintptr_t)sem_poll;
    if (!strcmp(name,"4DM06U2BNEY#p#J")) return (uintptr_t)sem_cancel;
    if (!strcmp(name,"R1Jvn8bSCW8#p#J")) return (uintptr_t)sem_delete;
    return 0;
}
void runtime_sema_report(void) {
    printf("Runtime: semaphores created=%zu, deleted=%zu, acquired=%zu, signals=%zu, timeouts=%zu (wake after unlock %s, per-semaphore locks %s, spin %d us)\n",
           __atomic_load_n(&created,__ATOMIC_RELAXED),__atomic_load_n(&deleted,__ATOMIC_RELAXED),__atomic_load_n(&acquired,__ATOMIC_RELAXED),
           __atomic_load_n(&signaled,__ATOMIC_RELAXED),__atomic_load_n(&timed_out,__ATOMIC_RELAXED),
           wake_after_unlock() ? "on" : "off",per_sema() ? "on" : "off",spin_us());
}
#else
uintptr_t runtime_sema_resolve(const char *name) { (void)name; return 0; }
void runtime_sema_report(void) { puts("Runtime: Windows semaphore backend not implemented"); }
unsigned runtime_sema_waiters(uint32_t id) { (void)id; return 0; }
#endif
