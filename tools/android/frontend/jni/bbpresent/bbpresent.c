/* libbbpresent.so: the app's end of the Bionic game's frame path (tools/android/present/
 * bb_present_proto.h). Listens on a unix socket, receives AHardwareBuffers and frames from the
 * game process and shows them with an ASurfaceControl child of the SurfaceView, scaled to fit.
 *
 * minSdk is 28: ASurfaceControl / ASurfaceTransaction (API 29) are resolved with dlsym; without
 * them frames are dropped (released at once) and start() says so. All state is behind one mutex.
 * The receive thread owns the socket; the display callbacks (any thread) answer RELEASE.
 *
 * Two presentation modes, chosen by the game in HELLO (BB_PRESENT_FLAG_FIFO; bbport.ini vsync, or Lossless
 * Scaling frame generation) and changed by its MODE message while it runs (set_fifo):
 *
 *  - Newest wins ("VSync off", the default): present_frame() applies a transaction per FRAME at once.
 *    SurfaceFlinger latches at most one buffer per refresh, so frames that arrive within one refresh
 *    replace each other: the newest is shown, the others never are (their buffers come back through
 *    on_complete as the "replaced" buffer). No tearing, lowest latency.
 *
 *  - FIFO ("VSync on"): at most ONE transaction is outstanding. A FRAME that arrives while the previous
 *    transaction is outstanding waits in a queue; when that one is done, the next queued frame is
 *    applied. So each frame is on screen for at least one refresh, in order, and with the display
 *    slower than the game the game is paced by the refresh rate: the
 *    queue is bounded (a frame in it is a buffer the game does not get back, and the game holds one
 *    to render, so with `count` buffers the app holds at most count of them: the one on the display,
 *    the outstanding one and count - 2 queued; the array has room for BB_PRESENT_MAX_BUFFERS).
 *
 * "Done" means LATCHED, not presented: ASurfaceTransaction_setOnComplete fires after the frame has been
 * presented (its present fence), which is already past the latch deadline of the next refresh, so
 * gating the next transaction on it would show one frame every 2nd refresh (30 FPS on 60 Hz).
 * ASurfaceTransaction_setOnCommit (API 31) fires when SurfaceFlinger latches the transaction, early
 * in the refresh before the one that shows it; the next transaction applied right then is latched for
 * the following refresh. So with setOnCommit (resolved with dlsym) the commit callback clears the
 * outstanding transaction and the complete callback only answers RELEASE, as in the other mode. On
 * API 29/30 there is no setOnCommit: on_complete does both, and FIFO pacing may halve the rate there
 * (logged once).
 *
 * Who applies the next queued transaction: the receive thread, never a callback. The callbacks run on
 * a binder thread inside libgui's transaction-callback dispatch; whether applying another transaction
 * (which registers callbacks with the same TransactionCompletedListener) from inside one is safe
 * depends on its locking, which the NDK does not promise. So the callback only marks the transaction
 * done and wakes the receive thread through an eventfd; the receive thread polls the socket and the
 * eventfd, and applies from there (under the mutex like everything else). Cost: one thread wake-up
 * (well under a millisecond, far below the refresh interval).
 *
 * Callback ownership: each transaction has a DoneCtx (on_complete, frees it) and, in FIFO mode with
 * setOnCommit, a CommitCtx of its own (on_commit, frees it): each callback fires exactly once per
 * applied transaction, so each context has one owner and nothing is shared or counted. Both carry the
 * session and the transaction id; a callback of an older session or transaction does not touch
 * S.inflight.
 *
 * Optional parts the game asks for in HELLO (bb_present_proto.h; Lantern Engine port):
 *  - SAVE (BB_PRESENT_FLAG_SAVE): BbPresent.requestSave (MainActivity, before it stops or ends the game) sends
 *    SAVE and waits for SAVED a bounded time on save_cond (the receive thread signals it; a closed connection
 *    too). S.lock is released while it waits.
 *  - VSYNC (BB_PRESENT_FLAG_VSYNC, the game's BB_VBLANK_PACING=1): a thread of its own with a looper takes
 *    Choreographer frame callbacks (AChoreographer_postFrameCallback64, API 29, looked up at run time) while
 *    such a connection lasts and sends each vsync time, never blocking, only while frames are shown and at most
 *    VSYNC_AHEAD refreshes past the newest FRAME (the game reads them as it waits for releases: they never pile
 *    up in the socket, so RELEASE, which is sent blocking, never waits behind them).
 */
#include <android/choreographer.h>
#include <android/hardware_buffer.h>
#include <android/log.h>
#include <android/looper.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <android/surface_control.h>
#include <dlfcn.h>
#include <errno.h>
#include <jni.h>
#include <pthread.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "bb_present_proto.h"

#define TAG "BbPresent"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

/* API 29 entry points, from libandroid.so. */
static struct {
    ASurfaceControl* (*create_from_window)(ANativeWindow*, const char*);
    void (*release)(ASurfaceControl*);
    ASurfaceTransaction* (*txn_create)(void);
    void (*txn_delete)(ASurfaceTransaction*);
    void (*txn_apply)(ASurfaceTransaction*);
    void (*set_buffer)(ASurfaceTransaction*, ASurfaceControl*, AHardwareBuffer*, int);
    void (*set_geometry)(ASurfaceTransaction*, ASurfaceControl*, const ARect*, const ARect*, int32_t);
    void (*set_visibility)(ASurfaceTransaction*, ASurfaceControl*, int8_t);
    void (*set_transparency)(ASurfaceTransaction*, ASurfaceControl*, int8_t);
    void (*set_on_complete)(ASurfaceTransaction*, void*, void (*)(void*, ASurfaceTransactionStats*));
    void (*set_on_commit)(ASurfaceTransaction*, void*, void (*)(void*, ASurfaceTransactionStats*)); /* API 31, optional */
    int (*prev_release_fence)(ASurfaceTransactionStats*, ASurfaceControl*);
    void (*get_controls)(ASurfaceTransactionStats*, ASurfaceControl***, size_t*);
    void (*release_controls)(ASurfaceControl**);
    /* API 29, optional: HDR10 frames (BB_PRESENT_FLAG_HDR10). The ADataSpace enum is an int. */
    void (*set_dataspace)(ASurfaceTransaction*, ASurfaceControl*, int32_t);
    int ok;
} api;

/* ADATASPACE_BT2020_PQ (android/data_space.h): STANDARD_BT2020 | TRANSFER_ST2084 | RANGE_FULL. */
#define BBP_DATASPACE_BT2020_PQ 163971072
/* ADATASPACE_UNKNOWN: a control's dataspace until one is set (SurfaceFlinger takes the buffers as sRGB). */
#define BBP_DATASPACE_UNKNOWN 0

static void load_api(void) {
    void* lib = dlopen("libandroid.so", RTLD_NOW);
    if (!lib) return;
    *(void**)&api.set_on_commit = dlsym(lib, "ASurfaceTransaction_setOnCommit"); /* optional */
    *(void**)&api.set_dataspace = dlsym(lib, "ASurfaceTransaction_setBufferDataSpace"); /* optional */
#define SYM(field, name) if (!(*(void**)&api.field = dlsym(lib, name))) return
    SYM(create_from_window, "ASurfaceControl_createFromWindow");
    SYM(release, "ASurfaceControl_release");
    SYM(txn_create, "ASurfaceTransaction_create");
    SYM(txn_delete, "ASurfaceTransaction_delete");
    SYM(txn_apply, "ASurfaceTransaction_apply");
    SYM(set_buffer, "ASurfaceTransaction_setBuffer");
    SYM(set_geometry, "ASurfaceTransaction_setGeometry");
    SYM(set_visibility, "ASurfaceTransaction_setVisibility");
    SYM(set_transparency, "ASurfaceTransaction_setBufferTransparency");
    SYM(set_on_complete, "ASurfaceTransaction_setOnComplete");
    SYM(prev_release_fence, "ASurfaceTransactionStats_getPreviousReleaseFenceFd");
    SYM(get_controls, "ASurfaceTransactionStats_getASurfaceControls");
    SYM(release_controls, "ASurfaceTransactionStats_releaseASurfaceControls");
#undef SYM
    api.ok = 1;
}

typedef struct {
    uint32_t generation, index, width, height;
    uint64_t frame;
    int fence; /* acquire fence, owned here; -1 none */
} Queued;

static struct {
    pthread_mutex_t lock;
    int started;
    int server_fd;
    char path[108];
    pthread_t thread;
    /* Display. */
    ANativeWindow* window;
    ASurfaceControl* sc;
    int last_set; /* buffer index of the newest transaction, -1 none */
    /* FIFO mode (the connection's HELLO flags): frames wait in queue[] while a transaction is
     * outstanding. inflight is the id (txn_seq) of the newest transaction not yet completed, 0 none;
     * on_complete of an older one (after a surface loss, say) does not clear it. */
    int fifo;
    /* HDR10 frames (the connection's HELLO asked for BB_PRESENT_FLAG_HDR10 and the API has the dataspace call):
     * every transaction tags its buffer BT2020_PQ. */
    int hdr10;
    /* S.sc was given BT2020_PQ by a transaction (it keeps a dataspace once set: an SDR connection after an HDR one on
     * the same control sets it back to UNKNOWN). 0 for a new control. */
    int sc_pq;
    /* The app asks for no display work (an online game while the app is in the background or the screen is off: the
     * game must keep running, never block on a frame that nobody shows). Frames are released at once, paced. */
    int hold;
    Queued queue[BB_PRESENT_MAX_BUFFERS];
    uint32_t queue_head, queue_len;
    uint64_t txn_seq, inflight;
    int wake_fd; /* eventfd: on_complete -> the receive thread (apply the next queued frame) */
    /* Connection (session ids tell the display callbacks which connection they belong to). */
    int conn_fd;
    uint32_t session;
    uint32_t generation;
    uint32_t count;
    AHardwareBuffer* bufs[BB_PRESENT_MAX_BUFFERS];
    atomic_ullong frames;
    /* The optional parts the app agreed to in its HELLO answer (BB_PRESENT_FLAG_SAVE / _VSYNC); 0 without a
     * connection. */
    uint32_t peer_flags;
    /* SAVE requests: the newest id sent and the newest id answered (process lifetime, never reset). */
    uint64_t save_seq, saved_seq;
    /* VSYNC messages sent since the newest FRAME. */
    uint32_t vsync_since_frame;
} S = {.lock = PTHREAD_MUTEX_INITIALIZER, .server_fd = -1, .conn_fd = -1, .last_set = -1, .wake_fd = -1};

/* SAVED (or a closed connection) wakes BbPresent.requestSave. CLOCK_MONOTONIC; set up once in nativeStart. */
static pthread_cond_t save_cond;
static int save_cond_ready;

/* VSYNC: sent only this many refreshes past the newest FRAME (see the top of the file). */
#define VSYNC_AHEAD 4u

/* ---- lock held for everything below unless noted ---- */

static void send_release(uint32_t generation, uint32_t index, uint64_t frame, int fence) {
    bb_present_msg m = bb_present_make(BB_PRESENT_RELEASE);
    m.generation = generation;
    m.index = index;
    m.frame = frame;
    if (S.conn_fd >= 0) {
        int r = bb_present_send(S.conn_fd, &m, fence);
        if (r != 0) LOGE("release send failed: %d", r);
    }
    if (fence >= 0) close(fence);
}

/* Empties the FIFO queue. release: answer RELEASE for each frame with its own acquire fence (the
 * game's writes are what its buffer still waits for), as for a frame dropped for want of a display;
 * else the buffers are gone (RESET, new HELLO, connection closed): only the fences are closed. */
static void clear_queue(int release) {
    while (S.queue_len) {
        Queued* q = &S.queue[S.queue_head];
        if (release) send_release(q->generation, q->index, q->frame, q->fence);
        else if (q->fence >= 0) close(q->fence);
        S.queue_head = (S.queue_head + 1) % BB_PRESENT_MAX_BUFFERS;
        S.queue_len--;
    }
    S.queue_head = 0;
}

static void drop_buffers(void) {
    clear_queue(0);
    S.inflight = 0;
    for (uint32_t i = 0; i < BB_PRESENT_MAX_BUFFERS; ++i) {
        if (S.bufs[i]) AHardwareBuffer_release(S.bufs[i]);
        S.bufs[i] = NULL;
    }
    S.last_set = -1;
}

static void drop_surface_control(void) {
    /* No display: queued frames are dropped like any frame that arrives without one. A transaction
     * still outstanding on the old control is forgotten (its on_complete changes nothing). */
    clear_queue(1);
    S.inflight = 0;
    if (S.sc) {
        /* The newest buffer is on the display until the control goes: its release has no fence. */
        if (S.last_set >= 0 && S.conn_fd >= 0)
            send_release(S.generation, (uint32_t)S.last_set, 0, -1);
        S.last_set = -1;
        api.release(S.sc);
        S.sc = NULL;
    }
}

static void make_surface_control(void) {
    if (!api.ok || !S.window || S.sc) return;
    S.sc = api.create_from_window(S.window, "bbpresent");
    S.sc_pq = 0;
    if (!S.sc) LOGE("ASurfaceControl_createFromWindow failed");
    else LOGI("surface control created");
}

typedef struct {
    uint32_t session, generation, index; /* the buffer the transaction replaced; index == ~0: none */
    uint64_t frame;
    uint64_t seq; /* the transaction's id (S.txn_seq), compared with S.inflight */
    int gates;    /* FIFO without a commit callback: this on_complete ends the outstanding state */
} DoneCtx;

typedef struct {
    uint32_t session;
    uint64_t seq;
} CommitCtx;

static void wake_receiver(void) {
    uint64_t one = 1;
    if (S.wake_fd >= 0 && write(S.wake_fd, &one, sizeof one) < 0 && errno != EAGAIN)
        LOGE("wake failed: %s", strerror(errno));
}

static void on_complete(void* ctx_, ASurfaceTransactionStats* stats) {
    DoneCtx* ctx = ctx_;
    int fence = -1;
    ASurfaceControl** controls = NULL;
    size_t n = 0;
    api.get_controls(stats, &controls, &n);
    if (n > 0) fence = api.prev_release_fence(stats, controls[0]);
    if (controls) api.release_controls(controls);
    pthread_mutex_lock(&S.lock);
    if (ctx->index != ~0u && ctx->session == S.session && S.conn_fd >= 0) {
        send_release(ctx->generation, ctx->index, ctx->frame, fence);
    } else if (fence >= 0) {
        close(fence);
    }
    /* FIFO: this transaction is on the display, the next queued frame may go (applied by the
     * receive thread, see the top of the file). */
    if (ctx->gates && S.fifo && ctx->session == S.session && ctx->seq == S.inflight) {
        S.inflight = 0;
        if (S.queue_len) wake_receiver();
    }
    pthread_mutex_unlock(&S.lock);
    free(ctx);
}

/* FIFO, API 31: SurfaceFlinger latched the transaction; the next queued frame may go. */
static void on_commit(void* ctx_, ASurfaceTransactionStats* stats) {
    (void)stats;
    CommitCtx* ctx = ctx_;
    pthread_mutex_lock(&S.lock);
    if (S.fifo && ctx->session == S.session && ctx->seq == S.inflight) {
        S.inflight = 0;
        if (S.queue_len) wake_receiver();
    }
    pthread_mutex_unlock(&S.lock);
    free(ctx);
}

/* Hands one frame to SurfaceFlinger: a transaction with the buffer, the fit-to-window geometry and
 * the acquire fence (taken). Needs S.sc and the API; the frame's buffer is checked by the callers. */
static void show_frame(uint32_t generation, uint32_t index, uint64_t frame, uint32_t width, uint32_t height,
                       int acquire_fd) {
    int w = ANativeWindow_getWidth(S.window), h = ANativeWindow_getHeight(S.window);
    if (w <= 0 || h <= 0) { w = (int)width; h = (int)height; }
    /* Fit the buffer into the window keeping its aspect. */
    int dw = w, dh = (int)((int64_t)w * height / (width ? width : 1));
    if (dh > h) { dh = h; dw = (int)((int64_t)h * width / (height ? height : 1)); }
    ARect src = {0, 0, (int32_t)width, (int32_t)height};
    ARect dst = {(w - dw) / 2, (h - dh) / 2, (w - dw) / 2 + dw, (h - dh) / 2 + dh};
    DoneCtx* ctx = malloc(sizeof *ctx);
    if (!ctx) { send_release(generation, index, frame, acquire_fd); return; }
    ctx->session = S.session;
    ctx->generation = S.generation;
    ctx->index = S.last_set >= 0 ? (uint32_t)S.last_set : ~0u; /* replaced by this transaction */
    ctx->frame = 0;
    ctx->seq = ++S.txn_seq;
    ctx->gates = 0;
    CommitCtx* commit = NULL;
    if (S.fifo) {
        if (api.set_on_commit && (commit = malloc(sizeof *commit))) {
            commit->session = ctx->session;
            commit->seq = ctx->seq;
        } else {
            ctx->gates = 1; /* no commit callback: the complete one gates (API 29/30, or no memory) */
        }
    }
    ASurfaceTransaction* t = api.txn_create();
    api.set_buffer(t, S.sc, S.bufs[index], acquire_fd); /* takes the fd */
    if (S.hdr10) api.set_dataspace(t, S.sc, BBP_DATASPACE_BT2020_PQ);
    else if (S.sc_pq) api.set_dataspace(t, S.sc, BBP_DATASPACE_UNKNOWN); /* set_dataspace exists: it set PQ */
    S.sc_pq = S.hdr10;
    api.set_geometry(t, S.sc, &src, &dst, 0);
    api.set_transparency(t, S.sc, ASURFACE_TRANSACTION_TRANSPARENCY_OPAQUE);
    api.set_visibility(t, S.sc, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
    api.set_on_complete(t, ctx, on_complete);
    if (commit) api.set_on_commit(t, commit, on_commit);
    api.txn_apply(t);
    api.txn_delete(t);
    S.last_set = (int)index;
    if (S.fifo) S.inflight = ctx->seq;
}

/* FIFO: applies the oldest queued frame when no transaction is outstanding. Called from the receive
 * thread only (a new frame, or the wake-up from on_complete). */
static void pump_queue(void) {
    while (S.fifo && S.queue_len && !S.inflight) {
        Queued q = S.queue[S.queue_head];
        S.queue_head = (S.queue_head + 1) % BB_PRESENT_MAX_BUFFERS;
        S.queue_len--;
        if (!S.sc || !api.ok || q.generation != S.generation || q.index >= S.count || !S.bufs[q.index]) {
            send_release(q.generation, q.index, q.frame, q.fence); /* cannot be shown: give it back */
            continue;
        }
        show_frame(q.generation, q.index, q.frame, q.width, q.height, q.fence); /* sets S.inflight: the loop ends */
    }
}

/* Warns once that FIFO may run at half rate (API 29/30: no commit callback). */
static void warn_fifo_without_commit(void) {
    static int warned;
    if (!warned && !api.set_on_commit) {
        warned = 1;
        LOGI("no ASurfaceTransaction_setOnCommit (needs Android 12): FIFO waits for the frame to be "
             "presented before the next, which may halve the frame rate");
    }
}

/* The game's MODE message: FIFO <-> newest wins, between two frames. Lock held.
 *  - FIFO -> newest wins: the newest queued frame is applied now (if it can be shown), every older
 *    queued frame is released unseen with its own acquire fence, as for any frame the display does
 *    not take. The transaction still outstanding stays (its callbacks only answer RELEASE now: they
 *    clear S.inflight only in FIFO mode, and S.inflight is 0 from here).
 *  - newest wins -> FIFO: nothing is queued yet and nothing outstanding counts, so the next frame is
 *    applied at once and the ones after it queue behind its commit. */
static void set_fifo(int fifo) {
    fifo = fifo != 0;
    if (fifo == S.fifo) return;
    S.fifo = fifo;
    S.inflight = 0;
    if (!fifo) {
        Queued newest = {0};
        int have = 0;
        while (S.queue_len) {
            Queued q = S.queue[S.queue_head];
            S.queue_head = (S.queue_head + 1) % BB_PRESENT_MAX_BUFFERS;
            S.queue_len--;
            if (have) send_release(newest.generation, newest.index, newest.frame, newest.fence); /* replaced unseen */
            newest = q;
            have = 1;
        }
        S.queue_head = 0;
        if (have) {
            if (!S.sc || !api.ok || newest.generation != S.generation || newest.index >= S.count ||
                !S.bufs[newest.index])
                send_release(newest.generation, newest.index, newest.frame, newest.fence);
            else
                show_frame(newest.generation, newest.index, newest.frame, newest.width, newest.height, newest.fence);
        }
    } else {
        warn_fifo_without_commit();
    }
    LOGI("presentation: %s", fifo ? "FIFO (VSync on)" : "newest frame (VSync off)");
}

static void present_frame(const bb_present_msg* m, int acquire_fd) {
    if (m->generation != S.generation || m->index >= S.count || !S.bufs[m->index]) {
        if (acquire_fd >= 0) close(acquire_fd);
        return; /* a frame of a set we do not have: nothing to show, nothing to release */
    }
    atomic_fetch_add(&S.frames, 1);
    S.vsync_since_frame = 0;
    if (!S.sc || !api.ok || S.hold) {
        /* No display now (surface lost, app paused, held): the frame is dropped; its own acquire fence
         * is the release (the game's writes are what the buffer still waits for). */
        send_release(m->generation, m->index, m->frame, acquire_fd);
        return;
    }
    if (!S.fifo) {
        show_frame(m->generation, m->index, m->frame, m->width, m->height, acquire_fd);
        return;
    }
    if (S.queue_len == BB_PRESENT_MAX_BUFFERS) {
        /* Cannot happen with a game that waits for RELEASE (it holds at most count <= MAX_BUFFERS
         * buffers); a broken one loses its oldest queued frame instead of growing the queue. */
        LOGE("frame queue full: dropping the oldest");
        Queued* old = &S.queue[S.queue_head];
        send_release(old->generation, old->index, old->frame, old->fence);
        S.queue_head = (S.queue_head + 1) % BB_PRESENT_MAX_BUFFERS;
        S.queue_len--;
    }
    uint32_t tail = (S.queue_head + S.queue_len) % BB_PRESENT_MAX_BUFFERS;
    S.queue[tail].generation = m->generation;
    S.queue[tail].index = m->index;
    S.queue[tail].width = m->width;
    S.queue[tail].height = m->height;
    S.queue[tail].frame = m->frame;
    S.queue[tail].fence = acquire_fd;
    S.queue_len++;
    pump_queue();
}

/* Held frames come back at once, so the game would render without any pacing: the receive thread spaces them (about
 * 30 per second at most: Lantern Engine's background frame limit, BB_BACKGROUND_FPS=30; the game's own rate, so it
 * keeps real time while nothing shows it, with half the work of 60). Receive thread only, lock not held. */
#define HOLD_FRAME_NS 33333333
static void hold_pace(void) {
    static struct timespec last;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    int64_t since = (int64_t)(now.tv_sec - last.tv_sec) * 1000000000 + (now.tv_nsec - last.tv_nsec);
    if (since >= 0 && since < HOLD_FRAME_NS) {
        struct timespec nap = {0, (long)(HOLD_FRAME_NS - since)};
        nanosleep(&nap, NULL);
        clock_gettime(CLOCK_MONOTONIC, &now);
    }
    last = now;
}

/* ---- VSYNC (lock not held unless noted) ---- */

typedef void (*frame_callback64)(int64_t frame_time_nanos, void* data);
static struct {
    pthread_mutex_t start_lock;
    int tried, ok;
    _Atomic(ALooper*) looper;
    void (*post64)(AChoreographer*, frame_callback64, void*);
    AChoreographer* choreographer; /* the vsync thread's own */
    int posted;                    /* a callback is pending (vsync thread only) */
} V = {.start_lock = PTHREAD_MUTEX_INITIALIZER};

/* Whether vsync times are wanted now: a connection that asked for them. Lock held. */
static int vsync_wanted(void) {
    return S.conn_fd >= 0 && (S.peer_flags & BB_PRESENT_FLAG_VSYNC);
}

static void on_vsync(int64_t frame_time_nanos, void* data) {
    (void)data;
    pthread_mutex_lock(&S.lock);
    int wanted = vsync_wanted();
    if (wanted && S.sc && api.ok && !S.hold && S.vsync_since_frame < VSYNC_AHEAD && frame_time_nanos > 0) {
        bb_present_msg m = bb_present_make(BB_PRESENT_VSYNC);
        m.frame = (uint64_t)frame_time_nanos; /* CLOCK_MONOTONIC, the game's steady_clock */
        int r = bb_present_send_nowait(S.conn_fd, &m);
        if (r == 0) S.vsync_since_frame++;
        else if (r != -EAGAIN) LOGE("vsync send failed: %d", r);
    }
    pthread_mutex_unlock(&S.lock);
    /* Follow every refresh while the connection wants them; the next HELLO asking for them starts it again. */
    if (wanted) V.post64(V.choreographer, on_vsync, NULL);
    else V.posted = 0;
}

static void* vsync_thread(void* unused) {
    (void)unused;
    ALooper* looper = ALooper_prepare(0);
    V.choreographer = AChoreographer_getInstance();
    atomic_store(&V.looper, looper);
    for (;;) {
        pthread_mutex_lock(&S.lock);
        int wanted = vsync_wanted();
        pthread_mutex_unlock(&S.lock);
        if (wanted && !V.posted && V.choreographer) {
            V.posted = 1;
            V.post64(V.choreographer, on_vsync, NULL);
        }
        /* Runs the callbacks; returns after them or when vsync_kick wakes it (a connection asked for vsync times). */
        ALooper_pollOnce(-1, NULL, NULL, NULL);
    }
    return NULL;
}

/* Starts the vsync thread once; 0 when vsync times cannot be had (Android 9: no postFrameCallback64). */
static int vsync_start(void) {
    pthread_mutex_lock(&V.start_lock);
    if (!V.tried) {
        V.tried = 1;
        void* lib = dlopen("libandroid.so", RTLD_NOW);
        if (lib) *(void**)&V.post64 = dlsym(lib, "AChoreographer_postFrameCallback64"); /* API 29 */
        pthread_t thread;
        if (V.post64 && pthread_create(&thread, NULL, vsync_thread, NULL) == 0) {
            pthread_detach(thread);
            V.ok = 1;
        } else {
            LOGI("vsync times are not available (needs Android 10)");
        }
    }
    int ok = V.ok;
    pthread_mutex_unlock(&V.start_lock);
    return ok;
}

/* Wakes the vsync thread to start its callbacks (if wanted). Any thread. Before the thread has its looper there is
 * nothing to wake: it checks by itself once it has one. */
static void vsync_kick(void) {
    ALooper* looper = atomic_load(&V.looper);
    if (looper) ALooper_wake(looper);
}

static void close_connection(void) {
    if (S.conn_fd >= 0) { close(S.conn_fd); S.conn_fd = -1; }
    S.session++;
    S.peer_flags = 0;
    S.hdr10 = 0;
    if (save_cond_ready) pthread_cond_broadcast(&save_cond); /* a waiting requestSave gives up */
    S.last_set = -1;
    drop_buffers(); /* also the FIFO queue (no connection to release to) and the outstanding id */
    S.count = 0;
    S.fifo = 0;
    /* The control stays: the next game connection shows on the same surface. */
}

/* Serves one connection until it ends. Called without the lock. */
static void serve(int fd) {
    pthread_mutex_lock(&S.lock);
    S.conn_fd = fd;
    S.session++;
    S.generation = 0;
    S.count = 0;
    S.fifo = 0;
    S.inflight = 0;
    S.peer_flags = 0;
    S.hdr10 = 0;
    pthread_mutex_unlock(&S.lock);
    LOGI("game connected");
    for (;;) {
        /* Block until the game sends something, or on_complete asks for the next queued frame. */
        struct pollfd pfds[2] = {{fd, POLLIN, 0}, {S.wake_fd, POLLIN, 0}};
        if (poll(pfds, 2, -1) < 0) {
            if (errno == EINTR) continue;
            LOGE("poll failed: %s", strerror(errno));
            break;
        }
        if (pfds[1].revents & POLLIN) {
            uint64_t n;
            if (read(S.wake_fd, &n, sizeof n) < 0 && errno != EAGAIN) LOGE("wake read failed: %s", strerror(errno));
            pthread_mutex_lock(&S.lock);
            pump_queue();
            pthread_mutex_unlock(&S.lock);
        }
        if (!(pfds[0].revents & (POLLIN | POLLHUP | POLLERR))) continue;
        bb_present_msg m;
        int fence = -1;
        int r = bb_present_recv(fd, &m, &fence, 0); /* no lock: data (or the close) is there */
        if (r != 0) {
            if (r != -ECONNRESET) LOGE("receive failed: %d", r);
            break;
        }
        pthread_mutex_lock(&S.lock);
        int stop = 0, paced = 0;
        switch (m.type) {
        case BB_PRESENT_HELLO: {
            if (m.version != BB_PRESENT_VERSION || m.count == 0 || m.count > BB_PRESENT_MAX_BUFFERS) {
                LOGE("bad HELLO: version %u (ours %u) count %u: the game and the app are not the same build",
                     m.version, BB_PRESENT_VERSION, m.count);
                stop = 1;
                break;
            }
            drop_buffers(); /* clears the FIFO queue too */
            S.generation = m.generation;
            S.count = m.count;
            S.fifo = (m.flags & BB_PRESENT_FLAG_FIFO) != 0;
            LOGI("presentation: %s", S.fifo ? "FIFO (VSync on)" : "newest frame (VSync off)");
            if (S.fifo) warn_fifo_without_commit();
            S.hdr10 = (m.flags & BB_PRESENT_FLAG_HDR10) != 0 && api.set_dataspace != NULL;
            if (m.flags & BB_PRESENT_FLAG_HDR10)
                LOGI("HDR10 frames: %s", S.hdr10 ? "on (BT2020_PQ)" : "refused (no ASurfaceTransaction_setBufferDataSpace)");
            bb_present_msg a = bb_present_make(BB_PRESENT_HELLO);
            a.generation = m.generation;
            a.flags = m.flags & BB_PRESENT_FLAGS_KNOWN; /* what the app will do */
            if ((a.flags & BB_PRESENT_FLAG_SAVE) && !save_cond_ready) a.flags &= ~BB_PRESENT_FLAG_SAVE;
            if ((a.flags & BB_PRESENT_FLAG_VSYNC) && !vsync_start()) a.flags &= ~BB_PRESENT_FLAG_VSYNC;
            if (!S.hdr10) a.flags &= ~BB_PRESENT_FLAG_HDR10;
            stop = bb_present_send(fd, &a, -1) != 0;
            if (!stop) {
                S.peer_flags = a.flags & (BB_PRESENT_FLAG_SAVE | BB_PRESENT_FLAG_VSYNC);
                S.vsync_since_frame = 0;
                if (S.peer_flags) LOGI("game asks for:%s%s", (S.peer_flags & BB_PRESENT_FLAG_SAVE) ? " save on pause" : "",
                                       (S.peer_flags & BB_PRESENT_FLAG_VSYNC) ? " vsync times" : "");
                if (S.peer_flags & BB_PRESENT_FLAG_VSYNC) vsync_kick();
            }
            break;
        }
        case BB_PRESENT_SAVED:
            if (m.frame > S.saved_seq) S.saved_seq = m.frame;
            if (save_cond_ready) pthread_cond_broadcast(&save_cond);
            break;
        case BB_PRESENT_RESET:
            drop_buffers(); /* clears the FIFO queue too: its frames belong to the old set */
            S.generation = m.generation;
            S.count = m.count <= BB_PRESENT_MAX_BUFFERS ? m.count : 0;
            break;
        case BB_PRESENT_BUFFER: {
            AHardwareBuffer* b = NULL;
            /* The buffer is the very next datagram. */
            pthread_mutex_unlock(&S.lock);
            int rr = AHardwareBuffer_recvHandleFromUnixSocket(fd, &b);
            pthread_mutex_lock(&S.lock);
            if (rr != 0 || !b) { LOGE("receiving buffer %u failed: %d", m.index, rr); stop = 1; break; }
            if (m.generation == S.generation && m.index < S.count) {
                if (S.bufs[m.index]) AHardwareBuffer_release(S.bufs[m.index]);
                S.bufs[m.index] = b;
            } else {
                AHardwareBuffer_release(b);
            }
            break;
        }
        case BB_PRESENT_MODE:
            set_fifo((m.flags & BB_PRESENT_FLAG_FIFO) != 0);
            break;
        case BB_PRESENT_FRAME:
            present_frame(&m, fence);
            fence = -1;
            paced = S.hold;
            break;
        case BB_PRESENT_BYE:
            stop = 1;
            break;
        default:
            break;
        }
        pthread_mutex_unlock(&S.lock);
        if (fence >= 0) close(fence);
        if (stop) break;
        if (paced) hold_pace();
    }
    pthread_mutex_lock(&S.lock);
    close_connection();
    pthread_mutex_unlock(&S.lock);
    LOGI("game disconnected");
}

static void* server_thread(void* unused) {
    (void)unused;
    for (;;) {
        int fd = accept4(S.server_fd, NULL, NULL, SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno == EINTR) continue;
            return NULL; /* closed by shutdown */
        }
        serve(fd);
    }
}

/* ---- JNI ---- */

JNIEXPORT jstring JNICALL Java_com_ducvd89_bloodborne_BbPresent_nativeStart(JNIEnv* env, jclass cls,
        jstring jpath) {
    (void)cls;
    const char* path = (*env)->GetStringUTFChars(env, jpath, NULL);
    char msg[160];
    pthread_mutex_lock(&S.lock);
    if (!save_cond_ready) { /* once per process; without it the app does not agree to SAVE */
        pthread_condattr_t attr;
        if (pthread_condattr_init(&attr) == 0) {
            if (pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) == 0 && pthread_cond_init(&save_cond, &attr) == 0)
                save_cond_ready = 1;
            pthread_condattr_destroy(&attr);
        }
    }
    if (!S.started) {
        load_api();
        if (S.wake_fd < 0) /* kept for the life of the process: the receive thread may still poll it */
            S.wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (S.wake_fd < 0) {
            snprintf(msg, sizeof msg, "eventfd failed: %s", strerror(errno));
            goto fail;
        }
        if (strlen(path) >= sizeof S.path) {
            snprintf(msg, sizeof msg, "socket path too long");
            goto fail;
        }
        int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
        struct sockaddr_un a;
        memset(&a, 0, sizeof a);
        a.sun_family = AF_UNIX;
        strcpy(a.sun_path, path);
        unlink(path);
        if (fd < 0 || bind(fd, (struct sockaddr*)&a, sizeof a) != 0 || listen(fd, 1) != 0) {
            snprintf(msg, sizeof msg, "cannot listen on %s: %s", path, strerror(errno));
            if (fd >= 0) close(fd);
            goto fail;
        }
        chmod(path, 0600);
        strcpy(S.path, path);
        S.server_fd = fd;
        S.started = 1;
        pthread_create(&S.thread, NULL, server_thread, NULL);
        LOGI("listening on %s, ASurfaceControl %s", path, api.ok ? "available" : "NOT available (Android 10+)");
    }
    pthread_mutex_unlock(&S.lock);
    (*env)->ReleaseStringUTFChars(env, jpath, path);
    return (*env)->NewStringUTF(env, "present running");
fail:
    pthread_mutex_unlock(&S.lock);
    (*env)->ReleaseStringUTFChars(env, jpath, path);
    return (*env)->NewStringUTF(env, msg);
}

JNIEXPORT void JNICALL Java_com_ducvd89_bloodborne_BbPresent_nativeSetSurface(JNIEnv* env, jclass cls,
        jobject surface) {
    (void)cls;
    pthread_mutex_lock(&S.lock);
    drop_surface_control();
    if (S.window) { ANativeWindow_release(S.window); S.window = NULL; }
    if (surface) {
        S.window = ANativeWindow_fromSurface(env, surface);
        make_surface_control();
    }
    pthread_mutex_unlock(&S.lock);
}

/* Hold on: queued frames go back unseen and every frame that follows is released at once (paced), as if no surface
 * were there; hold off: frames show again. The socket stays served either way. */
JNIEXPORT void JNICALL Java_com_ducvd89_bloodborne_BbPresent_nativeSetHold(JNIEnv* env, jclass cls, jboolean hold) {
    (void)env; (void)cls;
    pthread_mutex_lock(&S.lock);
    S.hold = hold ? 1 : 0;
    if (S.hold) {
        clear_queue(1);
        S.inflight = 0;
    }
    pthread_mutex_unlock(&S.lock);
}

/* Asks the game to save what a stop or a kill would lose (SAVE) and waits for its SAVED, at most timeout_ms.
 * 1: answered; 0: no answer in time; -1: nothing asked (no connection, or the game did not ask for SAVE in its
 * HELLO: an older game, or BB_SAVE_ON_PAUSE=0). The game is stopped or ended next either way. */
JNIEXPORT jint JNICALL Java_com_ducvd89_bloodborne_BbPresent_nativeRequestSave(JNIEnv* env, jclass cls,
        jint timeout_ms) {
    (void)env; (void)cls;
    pthread_mutex_lock(&S.lock);
    if (!save_cond_ready || S.conn_fd < 0 || !(S.peer_flags & BB_PRESENT_FLAG_SAVE)) {
        pthread_mutex_unlock(&S.lock);
        return -1;
    }
    uint64_t id = ++S.save_seq;
    uint32_t session = S.session;
    bb_present_msg m = bb_present_make(BB_PRESENT_SAVE);
    m.frame = id;
    if (bb_present_send(S.conn_fd, &m, -1) != 0) {
        pthread_mutex_unlock(&S.lock);
        return -1;
    }
    struct timespec deadline;
    clock_gettime(CLOCK_MONOTONIC, &deadline);
    int64_t ns = (int64_t)deadline.tv_nsec + (int64_t)(timeout_ms > 0 ? timeout_ms : 0) * 1000000;
    deadline.tv_sec += (time_t)(ns / 1000000000);
    deadline.tv_nsec = (long)(ns % 1000000000);
    while (S.saved_seq < id && S.session == session) {
        if (pthread_cond_timedwait(&save_cond, &S.lock, &deadline) == ETIMEDOUT) break;
    }
    int answered = S.saved_seq >= id;
    pthread_mutex_unlock(&S.lock);
    LOGI("save request %llu: %s", (unsigned long long)id, answered ? "saved" : "no answer in time");
    return answered ? 1 : 0;
}

JNIEXPORT jlong JNICALL Java_com_ducvd89_bloodborne_BbPresent_nativeFrames(JNIEnv* env, jclass cls) {
    (void)env; (void)cls;
    return (jlong)atomic_load(&S.frames);
}

JNIEXPORT void JNICALL Java_com_ducvd89_bloodborne_BbPresent_nativeShutdown(JNIEnv* env, jclass cls) {
    (void)env; (void)cls;
    pthread_mutex_lock(&S.lock);
    drop_surface_control();
    if (S.window) { ANativeWindow_release(S.window); S.window = NULL; }
    if (S.started) {
        shutdown(S.server_fd, SHUT_RDWR);
        close(S.server_fd);
        S.server_fd = -1;
        unlink(S.path);
        if (S.conn_fd >= 0) shutdown(S.conn_fd, SHUT_RDWR);
        S.started = 0;
    }
    pthread_mutex_unlock(&S.lock);
}
