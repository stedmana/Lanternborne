/* Stress test of the guest semaphores (src/runtime_sema.c) and condition variables (src/runtime_mutex.c) with many host
 * threads, standalone: it links only those two files and stubs of the wait profiler / blocked-thread registry.
 * Every switch of those files is read from the environment once, so tests/run_sync_stress.sh runs this binary once per
 * combination of BB_SEMA_WAKE_AFTER_UNLOCK, BB_SEMA_LOCK_PER_SEMA, BB_SEMA_SPIN_US and BB_COND_SKIP_IDLE (plain and
 * with ThreadSanitizer).
 *   cc -std=c11 -O2 -g -pthread -Isrc tests/test_sync_stress.c src/runtime_sema.c src/runtime_mutex.c -o sync-stress
 * Checks: error codes and limits, poll/trywait, timeouts (result, remaining time), token conservation under many
 * producers and consumers with mixed counts, need-ordered wakeups, cancel/delete waking every waiter with the right
 * result while other threads signal, a delete racing spinners, and condition variables (signal, broadcast with and
 * without the mutex held, timed waits, recursive mutexes) with no lost wakeup. A hang fails through alarm(). */
#define _GNU_SOURCE
#include "runtime.h"
#include <assert.h>
#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* stubs of the runtime pieces the two files use */
int runtime_wait_profiling(void) { return 0; }
void runtime_wait_note(int kind, uint64_t ns) { (void)kind; (void)ns; }
int runtime_block_begin(int kind, uintptr_t object, uintptr_t detail) { (void)kind; (void)object; (void)detail; return -1; }
void runtime_block_end(int slot) { (void)slot; }
uintptr_t runtime_sema_resolve(const char *name);
uintptr_t runtime_mutex_resolve(const char *name);
void runtime_sema_report(void);
void runtime_mutex_report(void);

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)
#define E(n) ((int32_t)(UINT32_C(0x80020000) | (n)))
typedef int32_t (ABI *SemCreate)(uint32_t *, const char *, uint32_t, int32_t, int32_t, const void *);
typedef int32_t (ABI *SemCount)(uint32_t, int32_t);
typedef int32_t (ABI *SemWait)(uint32_t, int32_t, uint32_t *);
typedef int32_t (ABI *SemCancel)(uint32_t, int32_t, int32_t *);
typedef int32_t (ABI *SemDelete)(uint32_t);
typedef int32_t (ABI *P1)(void *);
typedef int32_t (ABI *P2)(void *, void *);
typedef int32_t (ABI *P2i)(void *, int);
typedef int32_t (ABI *P3)(void *, void *, const char *);
typedef int32_t (ABI *CondTimed)(void *, void *, uint32_t);
static SemCreate sem_create; static SemCount sem_signal, sem_poll; static SemWait sem_wait; static SemCancel sem_cancel; static SemDelete sem_delete;
static P3 mutex_init, cond_init; static P1 mutex_lock, mutex_unlock, cond_signal, cond_broadcast, attr_init; static P2 cond_wait; static P2i attr_type;
static CondTimed cond_timedwait;
static void resolve(void) {
    sem_create = (SemCreate)runtime_sema_resolve("188x57JYp0g#p#J");
    sem_wait = (SemWait)runtime_sema_resolve("Zxa0VhQVTsk#p#J");
    sem_signal = (SemCount)runtime_sema_resolve("4czppHBiriw#p#J");
    sem_poll = (SemCount)runtime_sema_resolve("12wOHk8ywb0#p#J");
    sem_cancel = (SemCancel)runtime_sema_resolve("4DM06U2BNEY#p#J");
    sem_delete = (SemDelete)runtime_sema_resolve("R1Jvn8bSCW8#p#J");
    mutex_init = (P3)runtime_mutex_resolve("cmo1RIYva9o#p#J");
    mutex_lock = (P1)runtime_mutex_resolve("9UK1vLZQft4#p#J");
    mutex_unlock = (P1)runtime_mutex_resolve("tn3VlD0hG60#p#J");
    attr_init = (P1)runtime_mutex_resolve("F8bUHwAG284#p#J");
    attr_type = (P2i)runtime_mutex_resolve("iMp8QpE+XO4#p#J");
    cond_init = (P3)runtime_mutex_resolve("2Tb92quprl0#p#J");
    cond_wait = (P2)runtime_mutex_resolve("WKAXJ4XBPQ4#p#J");
    cond_timedwait = (CondTimed)runtime_mutex_resolve("BmMjYxmew1w#p#J");
    cond_signal = (P1)runtime_mutex_resolve("kDh-NfxgMtE#p#J");
    cond_broadcast = (P1)runtime_mutex_resolve("JGgj7Uvrl+A#p#J");
    CHECK(sem_create && sem_wait && sem_signal && sem_poll && sem_cancel && sem_delete);
    CHECK(mutex_init && mutex_lock && mutex_unlock && attr_init && attr_type && cond_init && cond_wait && cond_timedwait && cond_signal && cond_broadcast);
}
static uint64_t now_us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000 + (uint64_t)t.tv_nsec / 1000; }
static uint32_t rnd(uint32_t *s) { *s = *s * 1664525u + 1013904223u; return *s >> 8; }
static void spawn(pthread_t *t, int n, void *(*fn)(void *), void *arg) { for (int i = 0; i < n; ++i) CHECK(!pthread_create(&t[i], NULL, fn, arg)); }
static void join(pthread_t *t, int n) { for (int i = 0; i < n; ++i) CHECK(!pthread_join(t[i], NULL)); }

/* ---- 1. errors, limits, poll, timeouts (single thread) ---- */
static void basics(void) {
    uint32_t id, t;
    CHECK(sem_create(NULL, "x", 1, 0, 1, NULL) == E(22));
    CHECK(sem_create(&id, "x", 1, 2, 1, NULL) == E(22));
    CHECK(sem_create(&id, "x", 3, 0, 1, NULL) == E(22));
    CHECK(sem_create(&id, "x", 1, 1, 3, NULL) == 0);
    CHECK(sem_poll(id, 2) == E(16));          /* trywait: not enough */
    CHECK(sem_poll(id, 0) == E(22));
    CHECK(sem_poll(id, 4) == E(22));          /* more than the maximum */
    CHECK(sem_poll(id, 1) == 0);
    CHECK(sem_poll(id, 1) == E(16));
    CHECK(sem_signal(id, 4) == E(22));        /* over the maximum */
    CHECK(sem_signal(id, 0) == E(22));
    CHECK(sem_signal(id, 3) == 0);
    CHECK(sem_signal(id, 1) == E(22));        /* full */
    t = 0; CHECK(sem_wait(id, 1, &t) == 0);   /* tokens there: a zero timeout still succeeds */
    CHECK(sem_poll(id, 2) == 0);
    t = 0; CHECK(sem_wait(id, 1, &t) == E(60) && t == 0);
    t = 20000; uint64_t a = now_us();
    CHECK(sem_wait(id, 1, &t) == E(60) && t == 0);
    uint64_t took = now_us() - a;
    CHECK(took >= 19000 && took < 2000000);
    t = 5000000; CHECK(sem_signal(id, 1) == 0 && sem_wait(id, 1, &t) == 0 && t > 4000000 && t <= 5000000);
    int32_t n = -1;
    CHECK(sem_cancel(id, 4, &n) == E(22));
    CHECK(sem_cancel(id, -1, &n) == 0 && n == 0 && sem_poll(id, 1) == 0 && sem_poll(id, 1) == E(16)); /* back to initial = 1 */
    CHECK(sem_cancel(id, 3, &n) == 0 && sem_poll(id, 3) == 0);
    CHECK(sem_delete(id) == 0);
    CHECK(sem_delete(id) == E(3) && sem_signal(id, 1) == E(3) && sem_poll(id, 1) == E(3));
    t = 1000; CHECK(sem_wait(id, 1, &t) == E(3));
    CHECK(sem_cancel(id, 0, &n) == E(3));
}

/* ---- 2. token conservation: producers and consumers with mixed counts, untimed and timed waits ---- */
enum { PROD = 8, CONS = 12, MAXC = 64 };
static uint32_t cons_sem;
static volatile int stop_flag;
static long long produced, consumed, timeouts_seen;
static void *producer(void *arg) {
    uint32_t seed = (uint32_t)(uintptr_t)arg * 7919u + 1;
    long long mine = 0;
    for (int i = 0; i < 40000; ++i) {
        int32_t c = 1 + (int32_t)(rnd(&seed) % 3);
        int32_t r = sem_signal(cons_sem, c);
        if (r == E(22)) { sched_yield(); continue; }   /* full: try again later */
        CHECK(r == 0);
        mine += c;
        if (!(rnd(&seed) % 64)) usleep(rnd(&seed) % 200);
    }
    __atomic_fetch_add(&produced, mine, __ATOMIC_RELAXED);
    return NULL;
}
static void *consumer(void *arg) {
    uint32_t seed = (uint32_t)(uintptr_t)arg * 104729u + 3;
    long long mine = 0, to = 0;
    while (!__atomic_load_n(&stop_flag, __ATOMIC_ACQUIRE)) {
        int32_t need = 1 + (int32_t)(rnd(&seed) % 2);
        int32_t r;
        switch (rnd(&seed) % 3) {
        case 0: r = sem_poll(cons_sem, need); CHECK(r == 0 || r == E(16)); break;
        case 1: { uint32_t t = 1 + rnd(&seed) % 3000; r = sem_wait(cons_sem, need, &t); CHECK(r == 0 || (r == E(60) && t == 0)); if (r) ++to; break; }
        default: {
            /* untimed, but never past the end: a timed wait of 1 s works as "untimed" here and cannot hang the test */
            uint32_t t = 1000000; r = sem_wait(cons_sem, need, &t); CHECK(r == 0 || r == E(60)); if (r) ++to; break;
        }
        }
        if (!r) mine += need;
    }
    __atomic_fetch_add(&consumed, mine, __ATOMIC_RELAXED);
    __atomic_fetch_add(&timeouts_seen, to, __ATOMIC_RELAXED);
    return NULL;
}
static void conservation(void) {
    CHECK(sem_create(&cons_sem, "cons", 1, 0, MAXC, NULL) == 0);
    pthread_t p[PROD], c[CONS];
    stop_flag = 0; produced = consumed = 0;
    for (int i = 0; i < CONS; ++i) CHECK(!pthread_create(&c[i], NULL, consumer, (void *)(uintptr_t)(i + 1)));
    for (int i = 0; i < PROD; ++i) CHECK(!pthread_create(&p[i], NULL, producer, (void *)(uintptr_t)(i + 1)));
    join(p, PROD);
    usleep(50000);
    __atomic_store_n(&stop_flag, 1, __ATOMIC_RELEASE);
    join(c, CONS);
    long long left = 0;
    while (sem_poll(cons_sem, 1) == 0) ++left;
    printf("  conservation: produced %lld, consumed %lld, left %lld, timeouts %lld\n", produced, consumed, left, timeouts_seen);
    CHECK(produced == consumed + left);
    CHECK(sem_delete(cons_sem) == 0);
}

/* ---- 3. need ordering: a waiter that needs 3 does not block one behind it that needs 1 (served as the count allows) ---- */
static uint32_t ord_sem;
static int ord_got[2];
static void *ord_waiter(void *arg) { int i = (int)(uintptr_t)arg; uint32_t t = 3000000; ord_got[i] = sem_wait(ord_sem, i ? 1 : 3, &t) == 0; return NULL; }
static void ordering(void) {
    CHECK(sem_create(&ord_sem, "ord", 1, 0, 8, NULL) == 0);
    pthread_t a, b;
    ord_got[0] = ord_got[1] = 0;
    CHECK(!pthread_create(&a, NULL, ord_waiter, (void *)0));
    usleep(20000);
    CHECK(!pthread_create(&b, NULL, ord_waiter, (void *)1));
    usleep(20000);
    CHECK(sem_signal(ord_sem, 1) == 0);      /* only the one needing 1 can be served */
    CHECK(!pthread_join(b, NULL) && ord_got[1]);
    CHECK(!ord_got[0]);
    CHECK(sem_signal(ord_sem, 3) == 0);
    CHECK(!pthread_join(a, NULL) && ord_got[0]);
    CHECK(sem_poll(ord_sem, 1) == E(16));
    CHECK(sem_delete(ord_sem) == 0);
}

/* ---- 4. cancel and delete wake every waiter with the right result, while others signal ---- */
enum { WAITERS = 24 };
static uint32_t cd_sem;
static int32_t cd_result[WAITERS];
static int cd_finished;
static void *cd_waiter(void *arg) {
    int i = (int)(uintptr_t)arg;
    cd_result[i] = sem_wait(cd_sem, 2, NULL);
    __atomic_fetch_add(&cd_finished, 1, __ATOMIC_RELEASE);
    return NULL;
}
/* a few signals spread over the wait: some waiters get served, most stay queued for the cancel or delete */
static void *cd_signaller(void *arg) { (void)arg; for (int i = 0; i < 6; ++i) { int32_t r = sem_signal(cd_sem, 1); CHECK(r == 0 || r == E(22) || r == E(3)); if (r == E(3)) break; usleep(1500); } return NULL; }
static void cancel_delete(int do_delete) {
    int served = 0;
    for (int round = 0; round < 20; ++round) {
        CHECK(sem_create(&cd_sem, "cd", 1, 0, 2, NULL) == 0);
        pthread_t w[WAITERS], s[2];
        cd_finished = 0;
        for (int i = 0; i < WAITERS; ++i) { cd_result[i] = 12345; CHECK(!pthread_create(&w[i], NULL, cd_waiter, (void *)(uintptr_t)i)); }
        spawn(s, 2, cd_signaller, NULL);
        usleep(10000 + round * 500);
        int32_t n = -1;
        if (do_delete) CHECK(sem_delete(cd_sem) == 0);
        else {
            /* a cancel wakes the waiters queued at that moment; cancel until every waiter is out (served or cancelled) */
            for (int tries = 0; __atomic_load_n(&cd_finished, __ATOMIC_ACQUIRE) < WAITERS; ++tries) {
                CHECK(tries < 100000);
                CHECK(sem_cancel(cd_sem, 0, &n) == 0 && n >= 0 && n <= WAITERS);
                usleep(200);
            }
        }
        join(w, WAITERS);
        join(s, 2);
        for (int i = 0; i < WAITERS; ++i) {
            if (cd_result[i] == 0) { ++served; continue; }
            CHECK(do_delete ? (cd_result[i] == E(13) || cd_result[i] == E(3)) : cd_result[i] == E(85));
        }
        if (!do_delete) CHECK(sem_delete(cd_sem) == 0);
    }
    printf("  %s: %d of %d waits were served before it\n", do_delete ? "delete" : "cancel", served, 20 * WAITERS);
}

/* ---- 5. delete racing short waits (spin and block paths) and signals: no crash, no hang ---- */
static uint32_t race_sem;
static void *race_waiter(void *arg) {
    uint32_t seed = (uint32_t)(uintptr_t)arg + 11;
    for (int i = 0; i < 200; ++i) {
        uint32_t t = 200 + rnd(&seed) % 2000;
        int32_t r = (rnd(&seed) & 1) ? sem_wait(race_sem, 1, NULL) : sem_wait(race_sem, 1, &t);
        CHECK(r == 0 || r == E(60) || r == E(13) || r == E(3));
        if (r == E(13) || r == E(3)) break;
    }
    return NULL;
}
static void *race_signaller(void *arg) { (void)arg; for (;;) { int32_t r = sem_signal(race_sem, 1); if (r == E(3)) break; CHECK(r == 0 || r == E(22)); usleep(50); } return NULL; }
static void delete_race(void) {
    for (int round = 0; round < 30; ++round) {
        CHECK(sem_create(&race_sem, "race", 1, 0, 4, NULL) == 0);
        pthread_t w[16], s;
        for (int i = 0; i < 16; ++i) CHECK(!pthread_create(&w[i], NULL, race_waiter, (void *)(uintptr_t)(i + round * 16)));
        CHECK(!pthread_create(&s, NULL, race_signaller, NULL));
        usleep(2000 + (round % 7) * 1500);
        CHECK(sem_delete(race_sem) == 0);
        join(w, 16);
        CHECK(!pthread_join(s, NULL));
    }
}

/* ---- 6. many semaphores at once (ping-pong pairs): every handoff arrives ---- */
enum { PAIRS = 16, ROUNDS = 5000 };
static uint32_t ping[PAIRS], pong[PAIRS];
static void *pinger(void *arg) { int i = (int)(uintptr_t)arg; for (int r = 0; r < ROUNDS; ++r) { CHECK(sem_signal(ping[i], 1) == 0); CHECK(sem_wait(pong[i], 1, NULL) == 0); } return NULL; }
static void *ponger(void *arg) { int i = (int)(uintptr_t)arg; for (int r = 0; r < ROUNDS; ++r) { CHECK(sem_wait(ping[i], 1, NULL) == 0); CHECK(sem_signal(pong[i], 1) == 0); } return NULL; }
static void ping_pong(void) {
    pthread_t a[PAIRS], b[PAIRS];
    for (int i = 0; i < PAIRS; ++i) { CHECK(sem_create(&ping[i], "ping", 1, 0, 1, NULL) == 0); CHECK(sem_create(&pong[i], "pong", 1, 0, 1, NULL) == 0); }
    uint64_t t0 = now_us();
    for (int i = 0; i < PAIRS; ++i) { CHECK(!pthread_create(&a[i], NULL, pinger, (void *)(uintptr_t)i)); CHECK(!pthread_create(&b[i], NULL, ponger, (void *)(uintptr_t)i)); }
    join(a, PAIRS); join(b, PAIRS);
    printf("  ping-pong: %d handoffs in %.0f ms\n", PAIRS * ROUNDS * 2, (now_us() - t0) / 1000.0);
    for (int i = 0; i < PAIRS; ++i) { CHECK(sem_poll(ping[i], 1) == E(16) && sem_poll(pong[i], 1) == E(16)); CHECK(!sem_delete(ping[i]) && !sem_delete(pong[i])); }
}

/* ---- 7. condition variables: a bounded queue; signal and broadcast, with and without the mutex held; timed waits ---- */
enum { QCAP = 8, QPROD = 6, QCONS = 6, QITEMS = 30000 };
static void *qm, *not_empty, *not_full;
static int qcount, qdone;
static long long qput, qgot;
static void *qproducer(void *arg) {
    uint32_t seed = (uint32_t)(uintptr_t)arg * 31 + 5;
    for (int i = 0; i < QITEMS; ++i) {
        CHECK(mutex_lock(&qm) == 0);
        while (qcount == QCAP) {
            if (rnd(&seed) & 1) CHECK(cond_wait(&not_full, &qm) == 0);
            else { int32_t r = cond_timedwait(&not_full, &qm, 1000 + rnd(&seed) % 5000); CHECK(r == 0 || r == (int32_t)0x8002003c); }
        }
        ++qcount; ++qput;
        const int how = rnd(&seed) % 4;
        if (how == 0) { CHECK(cond_signal(&not_empty) == 0); CHECK(mutex_unlock(&qm) == 0); }
        else if (how == 1) { CHECK(cond_broadcast(&not_empty) == 0); CHECK(mutex_unlock(&qm) == 0); }
        else if (how == 2) { CHECK(mutex_unlock(&qm) == 0); CHECK(cond_signal(&not_empty) == 0); }     /* after the unlock */
        else { CHECK(mutex_unlock(&qm) == 0); CHECK(cond_broadcast(&not_empty) == 0); }
    }
    return NULL;
}
static void *qconsumer(void *arg) {
    uint32_t seed = (uint32_t)(uintptr_t)arg * 17 + 9;
    for (;;) {
        CHECK(mutex_lock(&qm) == 0);
        while (!qcount && !qdone) {
            if (rnd(&seed) & 1) CHECK(cond_wait(&not_empty, &qm) == 0);
            else { int32_t r = cond_timedwait(&not_empty, &qm, 500 + rnd(&seed) % 3000); CHECK(r == 0 || r == (int32_t)0x8002003c); }
        }
        if (!qcount && qdone) { CHECK(mutex_unlock(&qm) == 0); break; }
        --qcount; ++qgot;
        if (rnd(&seed) & 1) { CHECK(cond_signal(&not_full) == 0); CHECK(mutex_unlock(&qm) == 0); }
        else { CHECK(mutex_unlock(&qm) == 0); CHECK(cond_broadcast(&not_full) == 0); }
    }
    return NULL;
}
static void cond_queue(int recursive) {
    void *attr = NULL;
    CHECK(attr_init(&attr) == 0);
    CHECK(attr_type(&attr, recursive ? 2 : 1) == 0);
    CHECK(mutex_init(&qm, &attr, "q") == 0);
    CHECK(cond_init(&not_empty, NULL, "ne") == 0 && cond_init(&not_full, NULL, "nf") == 0);
    qcount = qdone = 0; qput = qgot = 0;
    pthread_t p[QPROD], c[QCONS];
    uint64_t t0 = now_us();
    for (int i = 0; i < QCONS; ++i) CHECK(!pthread_create(&c[i], NULL, qconsumer, (void *)(uintptr_t)(i + 1)));
    for (int i = 0; i < QPROD; ++i) CHECK(!pthread_create(&p[i], NULL, qproducer, (void *)(uintptr_t)(i + 1)));
    join(p, QPROD);
    CHECK(mutex_lock(&qm) == 0); qdone = 1; CHECK(cond_broadcast(&not_empty) == 0); CHECK(mutex_unlock(&qm) == 0);
    join(c, QCONS);
    printf("  cond queue (%s): %lld put, %lld got in %.0f ms\n", recursive ? "recursive" : "errorcheck", qput, qgot, (now_us() - t0) / 1000.0);
    CHECK(qput == (long long)QPROD * QITEMS && qgot == qput && qcount == 0);
}
/* The no-mutex race the skip must not make worse: the flag is set under the mutex, the signal sent after the unlock. */
static void *flag_m, *flag_c;
static int flag_v;
static void *flag_waiter(void *arg) {
    (void)arg;
    CHECK(mutex_lock(&flag_m) == 0);
    while (!flag_v) CHECK(cond_wait(&flag_c, &flag_m) == 0);
    CHECK(mutex_unlock(&flag_m) == 0);
    return NULL;
}
static void cond_handoff(void) {
    CHECK(mutex_init(&flag_m, NULL, "f") == 0 && cond_init(&flag_c, NULL, "f") == 0);
    for (int round = 0; round < 3000; ++round) {
        flag_v = 0;
        pthread_t w[3];
        spawn(w, 3, flag_waiter, NULL);
        if (round & 1) usleep(round % 50);
        CHECK(mutex_lock(&flag_m) == 0); flag_v = 1; CHECK(mutex_unlock(&flag_m) == 0);
        CHECK(cond_broadcast(&flag_c) == 0);
        join(w, 3);
    }
}

static void *watchdog(void *arg) { (void)arg; sleep(300); fprintf(stderr, "FAIL: hang (300 s)\n"); _exit(2); }
int main(int argc, char **argv) {
    (void)argc; (void)argv;
    pthread_t wd; pthread_create(&wd, NULL, watchdog, NULL); pthread_detach(wd);
    resolve();
    printf("sync stress: WAKE_AFTER_UNLOCK=%s LOCK_PER_SEMA=%s SPIN_US=%s COND_SKIP_IDLE=%s\n", getenv("BB_SEMA_WAKE_AFTER_UNLOCK") ?: "-",
           getenv("BB_SEMA_LOCK_PER_SEMA") ?: "-", getenv("BB_SEMA_SPIN_US") ?: "-", getenv("BB_COND_SKIP_IDLE") ?: "-");
    basics(); puts("  basics ok");
    ordering(); puts("  ordering ok");
    conservation();
    cancel_delete(0); puts("  cancel ok");
    cancel_delete(1); puts("  delete ok");
    delete_race(); puts("  delete race ok");
    ping_pong();
    cond_queue(0);
    cond_queue(1);
    cond_handoff(); puts("  cond handoff ok");
    runtime_sema_report();
    runtime_mutex_report();
    puts("sync stress: ok");
    return 0;
}
