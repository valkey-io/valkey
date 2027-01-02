/*
 * Copyright Valkey Contributors.
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

/* ae_qnx.c: QNX Neutrino (8.0) backend for the ae event library.
 *
 * QNX has no epoll, kqueue or event ports. Its native readiness primitive
 * is ionotify(): a one-shot request to the resource manager behind an fd
 * (io-sock for sockets) to deliver a sigevent once an input or output
 * condition holds. This backend asks for that sigevent as a pulse on a
 * private channel and sleeps in MsgReceivePulse().
 *
 * Five rules shape the code:
 *
 * 1. A pulse is a hint, never the truth. Every pulse names a bucket, and
 *    each fd of that bucket that has an arm in flight is asked again with
 *    ionotify(_NOTIFY_ACTION_POLLARM). The call returns the conditions that
 *    already hold, and only if none does it arms the fd again, so one
 *    message per fd both verifies the pulse and renews the arm. The
 *    conditions cover what poll() reports as hang-up and error: a closed
 *    peer is input, a reset is input and output, a refused connect is
 *    output; this was measured against io-sock and the pipe manager on
 *    QNX 8.0. poll() is not used at all.
 *
 * 2. Registered events are scarce. MsgRegisterEvent() is capped per
 *    process by RLIMIT_SIGEVENT_NP, which defaults to 256. That is also the
 *    hard limit, and raising it needs the PROCMGR_AID_RLIMIT ability, so
 *    the backend takes the limit as it finds it. Valkey wants maxclients +
 *    128 descriptors, so fds share events: an fd belongs to one bucket.
 *    When the limit allows one bucket per fd, each pulse names exactly one
 *    fd.
 *
 * 3. Busy fds and quiet fds do not share buckets. When fds must share,
 *    a quarter of the buckets hold the quiet fds and the rest hold the
 *    busy ones. An fd starts quiet, becomes busy the second time it fires
 *    (AE_QNX_PROMOTE_FIRES; a client that sends one request and then idles
 *    stays quiet), and
 *    turns quiet again after AE_QNX_DEMOTE_SCANS checks in a row found
 *    nothing. A pulse for a busy client then costs a check of the few busy
 *    fds in its bucket and never touches the idle connections, however
 *    many there are. Arming an fd replaces its previous arm, so an fd can
 *    change bucket at any time.
 *
 * 4. Each registered event is bound to one server. A bucket event is
 *    registered against an unconnected socket that stays open for the life
 *    of the loop, so io-sock, which serves every socket, may deliver it for
 *    any socket in the bucket. Pipes are served by a different process, so
 *    they share one more event, bound to the read end of a pipe of our own.
 *    An fd that is neither a socket nor a FIFO is refused with ENOTSUP, the
 *    way epoll refuses regular files. Build with -DAE_QNX_ANY_SERVER=1 to
 *    register every event with _NTO_REGEVENT_ALLOW_ANY_SERVER instead; rule
 *    1 then makes a forged pulse cost one check and nothing else.
 *
 * 5. The high-priority (QoS) loop is a second state whose pulses arrive on
 *    the main state's channel. ae.c asks the second state for a pollable
 *    fd and registers it with the main state. No fd stands for a QNX
 *    channel, so aeApiGetPollFd() hands out the second state's anchor
 *    socket as a token. When the main state is given that token, it links
 *    the two: the second state's events are registered again to send their
 *    pulses, under their own code, to the main channel. The main state
 *    then wakes for high-priority traffic and reports the token readable.
 *    Both states then touch each other's lists, and with io-threads ae.c
 *    may poll the main state on an IO thread while the main thread polls
 *    the QoS state, so a linked pair polls under one mutex.
 *
 * Arming is lazy: aeApiAddEvent() only records the mask and queues the fd.
 * Mask changes made by handlers during one loop iteration collapse into a
 * single ionotify() call. An fd that fired is queued the same way, so the
 * call that arms it again is also the check that finds more data waiting.
 * Deleting an event does not disarm it; a stale pulse costs one check of
 * its bucket and reports nothing.
 *
 * The calls used are documented in the QNX 8.0 C library reference, for
 * example https://www.qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.lib_ref/topic/i/ionotify.html
 * and, in the same directory, m/msgregisterevent.html and
 * m/msgreceivepulse.html.
 */

#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <sys/iomsg.h>
#include <sys/neutrino.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

/* Pulse codes. Codes from _PULSE_CODE_MINAVAIL up are free for
 * applications; the offset only makes the values easy to spot in a kernel
 * trace. */
#define AE_QNX_PULSE_CODE (_PULSE_CODE_MINAVAIL + 5)     /* value: bucket number */
#define AE_QNX_PIPE_CODE (_PULSE_CODE_MINAVAIL + 6)      /* the shared pipe event */
#define AE_QNX_QOS_PULSE_CODE (_PULSE_CODE_MINAVAIL + 7) /* bucket of the linked QoS state */
#define AE_QNX_QOS_PIPE_CODE (_PULSE_CODE_MINAVAIL + 8)  /* pipe event of the linked QoS state */

/* Registered events left free for the rest of the process (libc, timers,
 * modules, other event loops). 32 matches the descriptors Valkey keeps in
 * reserve for itself (CONFIG_MIN_RESERVED_FDS). */
#define AE_QNX_SIGEVENT_RESERVE 32

/* A state created after the limit is used up (the QoS state, or one more
 * loop in another thread) still gets this many buckets, out of the reserve. */
#define AE_QNX_MIN_BUCKETS 8

/* Rule 3. Fewer buckets than this are not split into quiet and busy. */
#define AE_QNX_SPLIT_MIN 16
/* Rule 3. How often a quiet fd fires before it moves to a busy bucket. With 1
 * every client that sends its first request becomes busy, including the idle
 * clients that connect, send one request and then sit; they stay in busy
 * buckets until AE_QNX_DEMOTE_SCANS checks have found nothing, and each of
 * those checks is a kernel message. */
#ifndef AE_QNX_PROMOTE_FIRES
#define AE_QNX_PROMOTE_FIRES 2
#endif
/* Rule 3. Checks in a row that find nothing before a busy fd turns quiet. */
#define AE_QNX_DEMOTE_SCANS 32

/* Documented default of RLIMIT_SIGEVENT_NP, used if getrlimit() fails. */
#define AE_QNX_SIGEVENT_DEFAULT 256

/* Rule 4. 0: events bound to io-sock and the pipe manager through anchor
 * descriptors. 1: _NTO_REGEVENT_ALLOW_ANY_SERVER, for a system where
 * binding does not work. The QoS loop needs the anchor socket and is off. */
#ifndef AE_QNX_ANY_SERVER
#define AE_QNX_ANY_SERVER 0
#endif

/* Optional sweep: every AE_QNX_SWEEP_MS milliseconds, check all registered
 * fds once. Off by default; a debugging aid for a resource manager that is
 * suspected of dropping a notification. */
#ifndef AE_QNX_SWEEP_MS
#define AE_QNX_SWEEP_MS 0
#endif

/* Counters for tuning, written at exit to the file named by the
 * AE_QNX_STATS environment variable. Off by default. */
#ifndef AE_QNX_STATS
#define AE_QNX_STATS 0
#endif
#if AE_QNX_STATS
#include <stdio.h>
#include <stdlib.h>
static struct {
    unsigned long long rounds, pulses, arm_calls, scan_calls, fired, quiet_scans, busy_scans, demoted, promoted;
    /* nanoseconds: inside ionotify(), blocked waiting for a pulse, and from
     * the first to the last call of aeApiPoll() */
    unsigned long long ns_ionotify, ns_wait, t_first, t_last;
} aeQnxStats;
static unsigned long long aeQnxStatsNow(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000000000ULL + (unsigned long long)ts.tv_nsec;
}
static void aeQnxStatsDump(void) {
    const char *path = getenv("AE_QNX_STATS");
    FILE *f = path ? fopen(path, "a") : NULL;
    if (f == NULL) return;
    fprintf(f,
            "pid %d rounds %llu pulses %llu arm_calls %llu scan_calls %llu fired %llu "
            "quiet_bucket_scans %llu busy_bucket_scans %llu promoted %llu demoted %llu "
            "ns_ionotify %llu ns_wait %llu ns_loop %llu\n",
            (int)getpid(), aeQnxStats.rounds, aeQnxStats.pulses, aeQnxStats.arm_calls, aeQnxStats.scan_calls,
            aeQnxStats.fired, aeQnxStats.quiet_scans, aeQnxStats.busy_scans, aeQnxStats.promoted,
            aeQnxStats.demoted, aeQnxStats.ns_ionotify, aeQnxStats.ns_wait,
            aeQnxStats.t_last - aeQnxStats.t_first);
    fclose(f);
}
#define AE_QNX_COUNT(field) (aeQnxStats.field++)
#define AE_QNX_TIME_START(var) unsigned long long var = aeQnxStatsNow()
#define AE_QNX_TIME_ADD(field, var) (aeQnxStats.field += aeQnxStatsNow() - (var))
#define AE_QNX_ROUND_TIME()                                                  \
    do {                                                                     \
        aeQnxStats.t_last = aeQnxStatsNow();                                 \
        if (aeQnxStats.t_first == 0) aeQnxStats.t_first = aeQnxStats.t_last; \
    } while (0)
#else
#define AE_QNX_COUNT(field) ((void)0)
#define AE_QNX_TIME_START(var) ((void)0)
#define AE_QNX_TIME_ADD(field, var) ((void)0)
#define AE_QNX_ROUND_TIME() ((void)0)
#endif

/* Per-fd flags. */
#define AE_QNX_QUEUED 1 /* on the rearm list */
#define AE_QNX_READY 2  /* on the ready list */
#define AE_QNX_PIPE 4   /* a FIFO: armed with pipe_ev, not a bucket event */
#define AE_QNX_BUSY 8   /* rule 3: lives in a busy bucket */
#define AE_QNX_TOKEN 16 /* rule 5: the linked QoS state's token, never armed */

typedef struct aeApiState {
    int chid; /* private channel that receives the pulses */
    int coid; /* side-channel connection the pulses are sent through */
    int setsize;

    int sock_anchor; /* unconnected socket the bucket events are bound to */
    int pipe_anchor; /* pipe read end pipe_ev is bound to */

    int nbuckets;
    int nquiet;                 /* buckets [0, nquiet) are quiet, the rest busy; == nbuckets: no split */
    struct sigevent *bucket_ev; /* registered events, one per bucket */
    unsigned char *bucket_hit;  /* bucket pulsed and not yet checked */
    int *hits;                  /* buckets pulsed and not yet checked */
    int nhits;
    struct sigevent pipe_ev; /* registered event shared by all FIFOs */
    int has_pipe_ev;
    int pipe_hit; /* pipe_ev pulsed and not yet checked */

    unsigned char *mask;  /* AE_READABLE | AE_WRITABLE the caller wants */
    unsigned char *armed; /* mask covered by an ionotify() arm in flight */
    unsigned char *flags; /* AE_QNX_* per-fd flags */
    unsigned char *rmask; /* for an fd on the ready list: what is ready */
    unsigned char *quiet; /* busy fd: checks in a row that found nothing; quiet fd: how often it has fired */
    int *rearm;           /* fds to arm at the start of the next round */
    int nrearm;
    int *ready; /* fds found ready and not yet reported */
    int nready;

    struct aeApiState *qos;    /* rule 5: the state whose pulses arrive on our channel */
    struct aeApiState *parent; /* rule 5, on that state: the state it is linked to */
    pthread_mutex_t poll_lock; /* rule 5: held by either aeApiPoll() of a linked pair */

#if AE_QNX_SWEEP_MS > 0
    uint64_t next_sweep_ns;
#endif
} aeApiState;

/* Registered events held by all ae loops in this process. Shared so that a
 * second loop (valkey-benchmark runs one per thread) leaves room for the
 * others instead of taking the whole limit. */
static int aeQnxEventsInUse = 0;

/* Rule 5: the state that last handed out its token in this thread. */
static _Thread_local struct aeApiState *aeQnxTokenOwner = NULL;

static int aeQnxEventBudget(void) {
    struct rlimit rl;

    if (getrlimit(RLIMIT_SIGEVENT_NP, &rl) == -1) return AE_QNX_SIGEVENT_DEFAULT;
    if (rl.rlim_cur == RLIM_INFINITY || rl.rlim_cur > INT_MAX) return INT_MAX;
    return (int)rl.rlim_cur;
}

static int aeQnxConditions(int mask) {
    int conds = 0;
    if (mask & AE_READABLE) conds |= _NOTIFY_COND_INPUT;
    if (mask & AE_WRITABLE) conds |= _NOTIFY_COND_OUTPUT;
    return conds;
}

static void aeQnxQueueRearm(aeApiState *state, int fd) {
    if (state->flags[fd] & AE_QNX_QUEUED) return;
    state->flags[fd] |= AE_QNX_QUEUED;
    state->rearm[state->nrearm++] = fd;
}

/* Rule 3: split the buckets once fds have to share them. Every arm in
 * flight was made with the unsplit layout, so all of them are made again. */
static void aeQnxSplitBuckets(aeApiState *state, int setsize) {
    if (state->nquiet != state->nbuckets) return;
    if (setsize <= state->nbuckets || state->nbuckets < AE_QNX_SPLIT_MIN) return;
    state->nquiet = state->nbuckets / 4;
    for (int fd = 0; fd < state->setsize; fd++) {
        if (state->mask[fd] == 0 || (state->flags[fd] & AE_QNX_TOKEN)) continue;
        state->armed[fd] = 0;
        aeQnxQueueRearm(state, fd);
    }
}

/* Grow or shrink every per-fd array to setsize. New slots start empty. */
static int aeQnxSizeFds(aeApiState *state, int setsize) {
    int old = state->setsize;

    /* ae.c only shrinks below maxfd + 1, so listed fds past the new end
     * have no mask left. Drop them while the lists still have their old
     * size: a deleted fd stays listed until the next round, so either list
     * can be longer than setsize. */
    int j = 0;
    for (int i = 0; i < state->nrearm; i++)
        if (state->rearm[i] < setsize) state->rearm[j++] = state->rearm[i];
    state->nrearm = j;
    j = 0;
    for (int i = 0; i < state->nready; i++)
        if (state->ready[i] < setsize) state->ready[j++] = state->ready[i];
    state->nready = j;

    state->mask = zrealloc(state->mask, setsize);
    state->armed = zrealloc(state->armed, setsize);
    state->flags = zrealloc(state->flags, setsize);
    state->rmask = zrealloc(state->rmask, setsize);
    state->quiet = zrealloc(state->quiet, setsize);
    state->rearm = zrealloc(state->rearm, sizeof(int) * setsize);
    state->ready = zrealloc(state->ready, sizeof(int) * setsize);
    if (setsize > old) {
        memset(state->mask + old, 0, setsize - old);
        memset(state->armed + old, 0, setsize - old);
        memset(state->flags + old, 0, setsize - old);
        memset(state->rmask + old, 0, setsize - old);
        memset(state->quiet + old, 0, setsize - old);
    }
    if (setsize < old) old = setsize;
    state->setsize = old; /* aeQnxSplitBuckets() walks the fds that exist */
    aeQnxSplitBuckets(state, setsize);
    state->setsize = setsize;
    return 0;
}

static void aeApiFree(aeApiState *state) {
    if (state == NULL) return;
    if (state->parent != NULL) {
        /* Unlink: the parent forgets the token. */
        aeApiState *parent = state->parent;
        parent->qos = NULL;
        if (state->sock_anchor >= 0 && state->sock_anchor < parent->setsize) {
            parent->mask[state->sock_anchor] = 0;
            parent->armed[state->sock_anchor] = 0;
            parent->flags[state->sock_anchor] = 0;
        }
    }
    if (state->qos != NULL) state->qos->parent = NULL;
    if (aeQnxTokenOwner == state) aeQnxTokenOwner = NULL;
    for (int b = 0; b < state->nbuckets; b++) MsgUnregisterEvent(&state->bucket_ev[b]);
    if (state->has_pipe_ev) MsgUnregisterEvent(&state->pipe_ev);
    __atomic_sub_fetch(&aeQnxEventsInUse, state->nbuckets + state->has_pipe_ev, __ATOMIC_RELAXED);
    if (state->coid != -1) ConnectDetach(state->coid);
    if (state->chid != -1) ChannelDestroy(state->chid);
    if (state->sock_anchor != -1) close(state->sock_anchor);
    if (state->pipe_anchor != -1) close(state->pipe_anchor);
    zfree(state->bucket_ev);
    zfree(state->bucket_hit);
    zfree(state->hits);
    zfree(state->mask);
    zfree(state->armed);
    zfree(state->flags);
    zfree(state->rmask);
    zfree(state->quiet);
    zfree(state->rearm);
    zfree(state->ready);
    pthread_mutex_destroy(&state->poll_lock);
    zfree(state);
}

#if !AE_QNX_ANY_SERVER
/* Open the two anchors: descriptors that are never armed or read, only
 * kept open so the events bound to their servers stay valid. */
static int aeQnxOpenAnchors(aeApiState *state) {
    int p[2];

    state->sock_anchor = socket(AF_INET, SOCK_STREAM, 0);
    if (state->sock_anchor == -1) return -1;
    fcntl(state->sock_anchor, F_SETFD, FD_CLOEXEC);
    if (pipe(p) == -1) return -1;
    close(p[1]);
    state->pipe_anchor = p[0];
    fcntl(state->pipe_anchor, F_SETFD, FD_CLOEXEC);
    return 0;
}
#endif

static aeApiState *aeApiCreate(int setsize) {
    aeApiState *state = zcalloc(sizeof(aeApiState));
    int bucket_server = _NTO_REGEVENT_ALLOW_ANY_SERVER;

#if AE_QNX_STATS
    static int stats_registered = 0;
    if (!stats_registered) {
        stats_registered = 1;
        atexit(aeQnxStatsDump);
    }
#endif
    state->chid = state->coid = state->sock_anchor = state->pipe_anchor = -1;
    if (pthread_mutex_init(&state->poll_lock, NULL) != 0) {
        zfree(state);
        return NULL;
    }
    /* FIXED_PRIORITY: a pulse must not change the priority of the thread
     * that runs the event loop. */
    state->chid = ChannelCreate(_NTO_CHF_PRIVATE | _NTO_CHF_FIXED_PRIORITY);
    if (state->chid == -1) goto err;
    state->coid = ConnectAttach(0, 0, state->chid, _NTO_SIDE_CHANNEL, _NTO_COF_CLOEXEC);
    if (state->coid == -1) goto err;
    aeQnxSizeFds(state, setsize);

#if !AE_QNX_ANY_SERVER
    if (aeQnxOpenAnchors(state) == -1) goto err;
    bucket_server = state->sock_anchor;
    SIGEV_PULSE_INT_INIT(&state->pipe_ev, state->coid, SIGEV_PULSE_PRIO_INHERIT, AE_QNX_PIPE_CODE, 0);
    if (MsgRegisterEvent(&state->pipe_ev, state->pipe_anchor) == -1) goto err;
    state->has_pipe_ev = 1;
    __atomic_add_fetch(&aeQnxEventsInUse, 1, __ATOMIC_RELAXED);
#endif

    int used = __atomic_load_n(&aeQnxEventsInUse, __ATOMIC_RELAXED);
    long want = (long)aeQnxEventBudget() - AE_QNX_SIGEVENT_RESERVE - used;
    if (want < AE_QNX_MIN_BUCKETS) want = AE_QNX_MIN_BUCKETS;
    if (want > setsize) want = setsize;
    if (want < 1) want = 1;

    state->bucket_ev = zcalloc(sizeof(struct sigevent) * want);
    state->bucket_hit = zcalloc(want);
    state->hits = zcalloc(sizeof(int) * want);
    for (long b = 0; b < want; b++) {
        struct sigevent *ev = &state->bucket_ev[b];
        SIGEV_PULSE_INT_INIT(ev, state->coid, SIGEV_PULSE_PRIO_INHERIT, AE_QNX_PULSE_CODE, (int)b);
        if (MsgRegisterEvent(ev, bucket_server) == -1) break;
        state->nbuckets++;
    }
    __atomic_add_fetch(&aeQnxEventsInUse, state->nbuckets, __ATOMIC_RELAXED);
    if (state->nbuckets == 0) goto err;
    state->nquiet = state->nbuckets;
    aeQnxSplitBuckets(state, setsize);
    return state;

err:
    aeApiFree(state);
    return NULL;
}

static int aeApiResize(aeApiState *state, int setsize) {
    return aeQnxSizeFds(state, setsize);
}

/* Rule 4: which registered event can serve fd. Returns AE_QNX_PIPE for a
 * FIFO, 0 for a socket (a bucket event), or -1 with errno set. */
static int aeQnxRoute(int fd) {
#if AE_QNX_ANY_SERVER
    AE_NOTUSED(fd);
    return 0;
#else
    struct stat st;

    if (fstat(fd, &st) == -1) return -1;
    if (S_ISSOCK(st.st_mode)) return 0;
    if (S_ISFIFO(st.st_mode)) return AE_QNX_PIPE;
    errno = ENOTSUP;
    return -1;
#endif
}

/* Rule 5: make qos deliver its pulses to state's channel. */
static int aeQnxLink(aeApiState *state, aeApiState *qos) {
    for (int b = 0; b < qos->nbuckets; b++) {
        struct sigevent *ev = &qos->bucket_ev[b];
        MsgUnregisterEvent(ev);
        SIGEV_PULSE_INT_INIT(ev, state->coid, SIGEV_PULSE_PRIO_INHERIT, AE_QNX_QOS_PULSE_CODE, b);
        if (MsgRegisterEvent(ev, qos->sock_anchor) == -1) return -1;
    }
    if (qos->has_pipe_ev) {
        MsgUnregisterEvent(&qos->pipe_ev);
        SIGEV_PULSE_INT_INIT(&qos->pipe_ev, state->coid, SIGEV_PULSE_PRIO_INHERIT, AE_QNX_QOS_PIPE_CODE, 0);
        if (MsgRegisterEvent(&qos->pipe_ev, qos->pipe_anchor) == -1) return -1;
    }
    /* Arms made with the old events are made again with the new ones. */
    for (int fd = 0; fd < qos->setsize; fd++) {
        if (qos->mask[fd] == 0) continue;
        qos->armed[fd] = 0;
        aeQnxQueueRearm(qos, fd);
    }
    state->qos = qos;
    qos->parent = state;
    return 0;
}

static int aeApiAddEvent(aeApiState *state, int fd, int curr_mask, int add_mask) {
    if (fd >= state->setsize) {
        errno = ERANGE;
        return -1;
    }
    if (aeQnxTokenOwner != NULL && aeQnxTokenOwner != state && fd == aeQnxTokenOwner->sock_anchor &&
        state->qos == NULL && aeQnxTokenOwner->parent == NULL) {
        if (aeQnxLink(state, aeQnxTokenOwner) == -1) return -1;
        aeQnxTokenOwner = NULL;
        state->flags[fd] = AE_QNX_TOKEN;
        state->armed[fd] = 0;
    }
    if (state->flags[fd] & AE_QNX_TOKEN) {
        state->mask[fd] = (curr_mask | add_mask) & (AE_READABLE | AE_WRITABLE);
        return 0;
    }
    /* A descriptor is routed when it first gets a mask; aeApiDelEvent()
     * clears the mask before the fd can be closed and its number reused.
     * The busy flag is kept: a number that is reused belongs to a client
     * that comes and goes, and a wrong guess is corrected by rule 3. */
    if (state->mask[fd] == 0) {
        int route = aeQnxRoute(fd);
        if (route == -1) return -1;
        state->flags[fd] = (state->flags[fd] & ~AE_QNX_PIPE) | route;
        if (route) state->flags[fd] &= ~AE_QNX_BUSY;
        if (!(state->flags[fd] & AE_QNX_BUSY)) state->quiet[fd] = 0; /* has not fired yet */
    }
    state->mask[fd] = (curr_mask | add_mask) & (AE_READABLE | AE_WRITABLE);
    /* An arm in flight that already covers the new mask is enough. */
    if (state->mask[fd] & ~state->armed[fd]) aeQnxQueueRearm(state, fd);
    return 0;
}

static void aeApiDelEvent(aeApiState *state, int fd, int curr_mask, int del_mask) {
    AE_NOTUSED(curr_mask);
    if (fd >= state->setsize) return;
    state->mask[fd] &= ~del_mask;
    /* Once nothing is wanted, forget the arm and what was found ready: if
     * this fd number is closed and reused, the new descriptor starts clean. */
    if (state->mask[fd] == 0) {
        state->armed[fd] = 0;
        state->rmask[fd] = 0;
    }
}

static const struct sigevent *aeQnxEventOf(aeApiState *state, int fd) {
    if (state->flags[fd] & AE_QNX_PIPE) return &state->pipe_ev;
    if (state->flags[fd] & AE_QNX_BUSY) return &state->bucket_ev[state->nquiet + fd % (state->nbuckets - state->nquiet)];
    return &state->bucket_ev[fd % state->nquiet];
}

/* Rule 1: one ionotify() call that either finds fd ready or arms it.
 * Returns 1 if fd went to the ready list, 0 if it is armed. A call that
 * fails counts as ready for everything asked: the handler then runs and
 * its read() or write() reports the error, as with POLLNVAL or POLLERR. */
static int aeQnxCheck(aeApiState *state, int fd) {
    int mask = state->mask[fd];
    int conds = aeQnxConditions(mask);
    int met, found = 0;

    AE_QNX_TIME_START(t0);
    do {
        met = ionotify(fd, _NOTIFY_ACTION_POLLARM, conds, aeQnxEventOf(state, fd));
    } while (met == -1 && errno == EINTR);
    AE_QNX_TIME_ADD(ns_ionotify, t0);
    if (met == -1) {
        found = mask;
    } else {
        if (met & _NOTIFY_COND_INPUT) found |= AE_READABLE;
        if (met & _NOTIFY_COND_OUTPUT) found |= AE_WRITABLE;
        found &= mask;
    }
    if (found == 0) {
        state->armed[fd] = mask;
        return 0;
    }
    state->armed[fd] = 0;
    if (!(state->flags[fd] & AE_QNX_READY)) {
        state->flags[fd] |= AE_QNX_READY;
        state->ready[state->nready++] = fd;
        state->rmask[fd] = 0;
    }
    state->rmask[fd] |= found;
    return 1;
}

/* Arm every queued fd; the ones already ready go to the ready list. */
static void aeQnxArmQueued(aeApiState *state) {
    for (int i = 0; i < state->nrearm; i++) {
        int fd = state->rearm[i];
        state->flags[fd] &= ~AE_QNX_QUEUED;
        if (state->mask[fd] == 0 || (state->flags[fd] & (AE_QNX_READY | AE_QNX_TOKEN))) continue;
        AE_QNX_COUNT(arm_calls);
        aeQnxCheck(state, fd);
    }
    state->nrearm = 0;
}

/* Rules 1 and 3: check the fds of a pulsed bucket that have an arm in
 * flight. The fds of a bucket are a stride through the fd space. */
static void aeQnxScanBucket(aeApiState *state, int b, int maxfd) {
    int busy = b >= state->nquiet;
    int step = busy ? state->nbuckets - state->nquiet : state->nquiet;

    if (busy)
        AE_QNX_COUNT(busy_scans);
    else
        AE_QNX_COUNT(quiet_scans);
    if (maxfd >= state->setsize) maxfd = state->setsize - 1;
    for (int fd = busy ? b - state->nquiet : b; fd <= maxfd; fd += step) {
        int flags = state->flags[fd];
        if (!state->armed[fd] || (flags & AE_QNX_PIPE) || !(flags & AE_QNX_BUSY) != !busy) continue;
        AE_QNX_COUNT(scan_calls);
        if (aeQnxCheck(state, fd)) continue;
        if (busy && ++state->quiet[fd] >= AE_QNX_DEMOTE_SCANS) {
            /* Quiet for long enough: move it to a quiet bucket. The arm
             * just made named the busy bucket, so make it again. */
            state->flags[fd] &= ~AE_QNX_BUSY;
            state->quiet[fd] = 0;
            AE_QNX_COUNT(demoted);
            aeQnxCheck(state, fd);
        }
    }
}

static int aeQnxPending(const aeApiState *state) {
    return state->nready > 0 || state->nhits > 0 || state->pipe_hit;
}

static void aeQnxMarkHit(aeApiState *state, const struct _pulse *pulse) {
    int code = pulse->code;

    if (code == AE_QNX_QOS_PULSE_CODE || code == AE_QNX_QOS_PIPE_CODE) {
        /* Rule 5: a pulse of the linked state, received on our channel. */
        state = state->qos;
        if (state == NULL) return;
        code = code == AE_QNX_QOS_PULSE_CODE ? AE_QNX_PULSE_CODE : AE_QNX_PIPE_CODE;
    }
    AE_QNX_COUNT(pulses);
    if (code == AE_QNX_PIPE_CODE) {
        state->pipe_hit = 1;
        return;
    }
    if (code != AE_QNX_PULSE_CODE) return;
    int b = pulse->value.sival_int;
    if (b < 0 || b >= state->nbuckets || state->bucket_hit[b]) return;
    state->bucket_hit[b] = 1;
    state->hits[state->nhits++] = b;
}

/* Receive one pulse. ns == NULL blocks; *ns == 0 does not block at all.
 * Returns 1 if a pulse arrived, 0 on timeout or signal. */
static int aeQnxReceive(aeApiState *state, const uint64_t *ns) {
    struct _pulse pulse;

    if (ns != NULL) {
        /* A NULL time makes the next receive fail with ETIMEDOUT at once
         * when nothing is queued. */
        if (TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_RECEIVE, NULL, *ns ? ns : NULL, NULL) == -1)
            panic("aeApiPoll: TimerTimeout, %s", strerror(errno));
    }
    if (MsgReceivePulse(state->chid, &pulse, sizeof(pulse), NULL) == -1) {
        if (errno == ETIMEDOUT || errno == EINTR) return 0;
        panic("aeApiPoll: MsgReceivePulse, %s", strerror(errno));
    }
    aeQnxMarkHit(state, &pulse);
    return 1;
}

#if AE_QNX_SWEEP_MS > 0
static uint64_t aeQnxNow(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}
#endif

static int aeApiPoll(aeApiState *state,
                     aeFiredEvent *fired,
                     aeFileEvent *events,
                     int setsize,
                     int maxfd,
                     struct timeval *tvp) {
    AE_NOTUSED(events);
    AE_NOTUSED(setsize);
    /* Rule 5: a linked QoS state has no channel traffic of its own. */
    aeApiState *rx = state->parent ? state->parent : state;
    aeApiState *qos = state->qos;
    /* The pair is linked once, while the loop is set up, before any IO
     * thread polls it. Both polls are then serialized on the main state. */
    pthread_mutex_t *lock = rx->qos != NULL ? &rx->poll_lock : NULL;
    int numevents = 0;

    if (lock) pthread_mutex_lock(lock);
    AE_QNX_COUNT(rounds);
#if AE_QNX_SWEEP_MS > 0
    uint64_t now = aeQnxNow();
    if (state->next_sweep_ns == 0) state->next_sweep_ns = now + AE_QNX_SWEEP_MS * 1000000ULL;
    if (now >= state->next_sweep_ns) {
        for (int fd = 0; fd <= maxfd && fd < state->setsize; fd++) {
            if (state->mask[fd] == 0 || (state->flags[fd] & AE_QNX_TOKEN)) continue;
            state->armed[fd] = 0;
            aeQnxQueueRearm(state, fd);
        }
        state->next_sweep_ns = now + AE_QNX_SWEEP_MS * 1000000ULL;
    }
#endif

    aeQnxArmQueued(state);
    /* The QoS state arms in its own aeApiPoll(), but ae.c calls that after
     * ours. What its handlers queued since must be armed before we sleep. */
    if (qos != NULL) aeQnxArmQueued(qos);

    /* Wait. Never sleep while something is known to be ready or unchecked. */
    uint64_t wait_ns = 0;
    const uint64_t *wait = &wait_ns;
    if (!aeQnxPending(state) && (qos == NULL || !aeQnxPending(qos))) {
        if (tvp == NULL) {
            wait = NULL;
        } else {
            wait_ns = (uint64_t)tvp->tv_sec * 1000000000ULL + (uint64_t)tvp->tv_usec * 1000ULL;
        }
    }
#if AE_QNX_SWEEP_MS > 0
    if (wait == NULL || wait_ns > state->next_sweep_ns - now) {
        wait_ns = state->next_sweep_ns - now;
        wait = &wait_ns;
    }
#endif

    AE_QNX_ROUND_TIME();
    AE_QNX_TIME_START(tw);
    int received = aeQnxReceive(rx, wait);
    AE_QNX_TIME_ADD(ns_wait, tw);
    if (received) {
        /* Drain what else is queued without blocking. Identical pending
         * pulses are merged by the kernel, so there are at most one per
         * registered event; the cap only guards against a flood of foreign
         * ones. */
        uint64_t zero = 0;
        int cap = rx->nbuckets + (rx->qos ? rx->qos->nbuckets : 0) + 16;
        for (int n = 0; n < cap && aeQnxReceive(rx, &zero); n++);
    }

    /* Check the fds of every pulsed bucket. */
    for (int h = 0; h < state->nhits; h++) {
        int b = state->hits[h];
        state->bucket_hit[b] = 0;
        aeQnxScanBucket(state, b, maxfd);
    }
    state->nhits = 0;
    /* The pipe event is shared by every FIFO. Valkey keeps only a few
     * pipes (module, RDB and slot-migration children), so a scan is fine. */
    if (state->pipe_hit) {
        state->pipe_hit = 0;
        for (int fd = 0; fd <= maxfd && fd < state->setsize; fd++)
            if (state->armed[fd] && (state->flags[fd] & AE_QNX_PIPE)) aeQnxCheck(state, fd);
    }

    /* Report. Each reported fd is queued, so that the start of the next
     * round arms it again or finds it still ready. */
    for (int i = 0; i < state->nready; i++) {
        int fd = state->ready[i];
        int mask = state->rmask[fd] & state->mask[fd];

        state->flags[fd] &= ~AE_QNX_READY;
        state->rmask[fd] = 0;
        if (state->mask[fd] == 0) continue;
        aeQnxQueueRearm(state, fd);
        if (mask == 0) continue;
        fired[numevents].fd = fd;
        fired[numevents].mask = mask;
        numevents++;
        AE_QNX_COUNT(fired);
        if (state->flags[fd] & AE_QNX_BUSY) {
            state->quiet[fd] = 0;
        } else if (state->nquiet != state->nbuckets && !(state->flags[fd] & AE_QNX_PIPE)) {
            /* Rule 3: for a quiet fd, quiet[] counts how often it has fired. */
            if (++state->quiet[fd] >= AE_QNX_PROMOTE_FIRES) {
                state->flags[fd] |= AE_QNX_BUSY;
                state->quiet[fd] = 0;
                AE_QNX_COUNT(promoted);
            }
        }
    }
    state->nready = 0;

    /* Rule 5: high-priority work is waiting. */
    if (qos != NULL && aeQnxPending(qos) && qos->sock_anchor < state->setsize &&
        (state->mask[qos->sock_anchor] & AE_READABLE)) {
        fired[numevents].fd = qos->sock_anchor;
        fired[numevents].mask = AE_READABLE;
        numevents++;
    }
    if (lock) pthread_mutex_unlock(lock);
    return numevents;
}

static int aeApiGetPollFd(aeApiState *state) {
    /* Rule 5. No descriptor stands for a QNX channel. The anchor socket is
     * handed out as a token; aeApiAddEvent() on another state recognizes it
     * and links the two. Without an anchor there is no QoS loop, as with
     * select and evport. */
    if (state->sock_anchor == -1) return -1;
    aeQnxTokenOwner = state;
    return state->sock_anchor;
}

static char *aeApiName(void) {
    return "qnx";
}
