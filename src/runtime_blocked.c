/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Blocked-thread registry for freeze reports (technique of Lantern Engine's blocked.c, here for Bionic/Linux): a
 * guest thread that blocks in a mutex, semaphore or condition variable notes it in a slot table keyed by its tid,
 * and runtime_blocked_report lists who waits on what. Only blocking paths register (a contended mutex lock, a
 * blocking semaphore wait, every condition wait), so the uncontended fast paths cost nothing. The report is
 * async-signal-safe (write(2) and hand-formatted numbers only, no locks, no dereference of the objects): the
 * watchdog (probe.c, SIGALRM) calls it before the thread stacks. */
#define _GNU_SOURCE
#include "runtime.h"
#include <string.h>
#ifndef _WIN32
#include <unistd.h>
#include <sys/syscall.h>
enum { SLOTS=1024 };
typedef struct { int tid, kind; uintptr_t object, detail; } Blocked;
static Blocked slots[SLOTS];
static int self_tid(void) {
    static __thread int tid;
    if (!tid) tid=(int)syscall(SYS_gettid);
    return tid;
}
int runtime_block_begin(int kind, uintptr_t object, uintptr_t detail) {
    const int tid=self_tid();
    for (unsigned i=0;i<SLOTS;++i) {
        Blocked *b=&slots[((unsigned)tid+i)%SLOTS];
        int expected=0;
        if (!__atomic_compare_exchange_n(&b->tid,&expected,tid,0,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED)) continue;
        __atomic_store_n(&b->object,object,__ATOMIC_RELAXED);
        __atomic_store_n(&b->detail,detail,__ATOMIC_RELAXED);
        __atomic_store_n(&b->kind,kind,__ATOMIC_RELEASE); /* published last: the report skips kind 0 */
        return (int)(b-slots);
    }
    return -1; /* table full: this wait is not reported */
}
void runtime_block_end(int slot) {
    if (slot<0 || slot>=SLOTS) return;
    __atomic_store_n(&slots[slot].kind,0,__ATOMIC_RELAXED);
    __atomic_store_n(&slots[slot].tid,0,__ATOMIC_RELEASE);
}
/* Appends text or a number to line (async-signal-safe). */
static size_t put(char *line, size_t at, size_t size, const char *text) {
    while (*text && at+1<size) line[at++]=*text++;
    return at;
}
static size_t put_number(char *line, size_t at, size_t size, uint64_t value, int hex) {
    char digits[24]; size_t n=0;
    const unsigned base=hex ? 16 : 10;
    do { digits[n++]="0123456789abcdef"[value%base]; value/=base; } while (value && n<sizeof(digits));
    if (hex) at=put(line,at,size,"0x");
    while (n && at+1<size) line[at++]=digits[--n];
    return at;
}
size_t runtime_blocked_report(int fd) {
    size_t reported=0;
    for (unsigned i=0;i<SLOTS;++i) {
        const int kind=__atomic_load_n(&slots[i].kind,__ATOMIC_ACQUIRE);
        const int tid=__atomic_load_n(&slots[i].tid,__ATOMIC_RELAXED);
        if (!kind || !tid) continue;
        const uintptr_t object=__atomic_load_n(&slots[i].object,__ATOMIC_RELAXED);
        const uintptr_t detail=__atomic_load_n(&slots[i].detail,__ATOMIC_RELAXED);
        char line[192]; size_t at=0;
        at=put(line,at,sizeof(line),"Blocked: thread ");
        at=put_number(line,at,sizeof(line),(uint64_t)tid,0);
        at=put(line,at,sizeof(line)," waits for ");
        if (kind==RUNTIME_BLOCK_MUTEX) {
            at=put(line,at,sizeof(line),"mutex ");
            at=put_number(line,at,sizeof(line),object,1);
            if (detail) { at=put(line,at,sizeof(line)," (recursive, held by thread "); at=put_number(line,at,sizeof(line),detail,0); at=put(line,at,sizeof(line),")"); }
        } else if (kind==RUNTIME_BLOCK_SEMA) {
            at=put(line,at,sizeof(line),"semaphore ");
            at=put_number(line,at,sizeof(line),object,0);
            at=put(line,at,sizeof(line)," (needs ");
            at=put_number(line,at,sizeof(line),detail,0);
            at=put(line,at,sizeof(line),")");
        } else {
            at=put(line,at,sizeof(line),"condition variable ");
            at=put_number(line,at,sizeof(line),object,1);
            at=put(line,at,sizeof(line)," (mutex ");
            at=put_number(line,at,sizeof(line),detail,1);
            at=put(line,at,sizeof(line),")");
        }
        line[at++]='\n';
        for (size_t done=0; done<at;) {
            const ssize_t n=write(fd,line+done,at-done);
            if (n<=0) break;
            done+=(size_t)n;
        }
        ++reported;
    }
    if (!reported) {
        static const char none[]="Blocked: no guest thread waits in a mutex, semaphore or condition variable\n";
        const ssize_t n=write(fd,none,sizeof(none)-1); (void)n;
    }
    return reported;
}
#else
int runtime_block_begin(int kind, uintptr_t object, uintptr_t detail) { (void)kind; (void)object; (void)detail; return -1; }
void runtime_block_end(int slot) { (void)slot; }
size_t runtime_blocked_report(int fd) { (void)fd; return 0; }
#endif
