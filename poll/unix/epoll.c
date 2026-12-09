/* Licensed to the Apache Software Foundation (ASF) under one or more
 * contributor license agreements.  See the NOTICE file distributed with
 * this work for additional information regarding copyright ownership.
 * The ASF licenses this file to You under the Apache License, Version 2.0
 * (the "License"); you may not use this file except in compliance with
 * the License.  You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "apr.h"
#include "apr_poll.h"
#include "apr_time.h"
#include "apr_portable.h"
#include "apr_arch_file_io.h"
#include "apr_arch_networkio.h"
#include "apr_arch_poll_private.h"
#include "apr_arch_inherit.h"
#if APR_HAS_THREADS
#include "apr_thread_mutex.h"
#include "apr_thread_cond.h"
#endif

#if defined(HAVE_EPOLL)

#include "apr_arch_poll_slots.h"

#if defined(HAVE_EPOLL_PWAIT2)
#include <time.h>
#endif

#ifdef EPOLLEXCLUSIVE
/* Whether reqevents make an exclusive registration (EPOLLEXCLUSIVE), which
 * can't be modified with EPOLL_CTL_MOD.  Linux refuses EPOLLEXCLUSIVE with
 * EPOLLONESHOT, EPOLLPRI or EPOLLRDHUP, so APR_POLLEXCL is ignored with
 * those, as a hint not honored.
 */
#define EPOLL_SET_EXCL(reqevents) \
    (((reqevents) & (APR_POLLEXCL | APR_POLLONESHOT | APR_POLLPRI \
                     | APR_POLLRDHUP)) == APR_POLLEXCL)
#else
#define EPOLL_SET_EXCL(reqevents) 0
#endif

static unsigned get_epoll_event(apr_int16_t event)
{
    unsigned rv = 0;

    if (event & APR_POLLIN)
        rv |= EPOLLIN;
    if (event & APR_POLLPRI)
        rv |= EPOLLPRI;
    if (event & APR_POLLOUT)
        rv |= EPOLLOUT;
#ifdef EPOLLEXCLUSIVE
    if (EPOLL_SET_EXCL(event))
        rv |= EPOLLEXCLUSIVE;
#endif
    if (event & APR_POLLONESHOT)
        rv |= EPOLLONESHOT;
    if (event & APR_POLLET)
        rv |= EPOLLET;
#ifdef EPOLLRDHUP
    if (event & APR_POLLRDHUP)
        rv |= EPOLLRDHUP;
#endif
    /* APR_POLLNVAL is not handled by epoll.  EPOLLERR and EPOLLHUP are return-only */

    return rv;
}

static apr_int16_t get_epoll_revent(unsigned event)
{
    apr_int16_t rv = 0;

    if (event & EPOLLIN)
        rv |= APR_POLLIN;
    if (event & EPOLLPRI)
        rv |= APR_POLLPRI;
    if (event & EPOLLOUT)
        rv |= APR_POLLOUT;
    if (event & EPOLLERR)
        rv |= APR_POLLERR;
    if (event & EPOLLHUP)
        rv |= APR_POLLHUP;
#ifdef EPOLLRDHUP
    if (event & EPOLLRDHUP)
        rv |= APR_POLLRDHUP;
#endif
    /* APR_POLLNVAL is not handled by epoll. */

    return rv;
}

/* What a pollset and a pollcb share.  It holds the epoll set, the rules to
 * add and remove its descriptors, the wait and the wakeup.  Each keeps its
 * own descriptors beside it.  A copying pollset keeps elements, a NOCOPY
 * pollset passes the caller's apr_pollfd_t in the epoll data, and the pollcb
 * keeps slots (apr_arch_poll_slots.h).
 */
struct epoll_set_t {
    int epoll_fd;
    struct epoll_event *events;     /* the polls' (size), not the pollers' */
    /* The pollset's or pollcb's wakeup pipe, NULL if not APR_POLLSET_WAKEABLE */
    apr_file_t **wakeup_pipe;
    volatile apr_uint32_t *wakeup_set;
#if APR_HAS_THREADS
    /* The lock of what the pollset or pollcb keeps beside the epoll set, if
     * it needs one, else NULL.  The epoll set itself is thread-safe.
     */
    apr_thread_mutex_t *lock;
#endif
};

#if APR_HAS_THREADS
#define epoll_set_lock(set) do { \
    if ((set)->lock) { \
        apr_thread_mutex_lock((set)->lock); \
    } \
} while (0)
#define epoll_set_unlock(set) do { \
    if ((set)->lock) { \
        apr_thread_mutex_unlock((set)->lock); \
    } \
} while (0)
#else
#define epoll_set_lock(set)   do { } while (0)
#define epoll_set_unlock(set) do { } while (0)
#endif

/* Create the set of a pollset or a pollcb of size descriptors, with its
 * wakeup pipe if wakeable (else NULL), and a lock if locked.
 */
static apr_status_t epoll_set_create(epoll_set_t **ret_set, apr_uint32_t size,
                                     apr_pool_t *p, apr_file_t **wakeup_pipe,
                                     volatile apr_uint32_t *wakeup_set,
                                     int locked)
{
    epoll_set_t *set;
    int fd;

#ifdef HAVE_EPOLL_CREATE1
    fd = epoll_create1(EPOLL_CLOEXEC);
#else
    fd = epoll_create(size);
#endif
    if (fd < 0) {
        return apr_get_netos_error();
    }

#ifndef HAVE_EPOLL_CREATE1
    {
        int fd_flags;

        if ((fd_flags = fcntl(fd, F_GETFD)) == -1
            || fcntl(fd, F_SETFD, fd_flags | FD_CLOEXEC) == -1) {
            apr_status_t rv = errno;

            close(fd);
            return rv;
        }
    }
#endif

    set = apr_pcalloc(p, sizeof(*set));
#if APR_HAS_THREADS
    if (locked) {
        apr_status_t rv = apr_thread_mutex_create(&set->lock,
                                                  APR_THREAD_MUTEX_DEFAULT, p);
        if (rv != APR_SUCCESS) {
            close(fd);
            return rv;
        }
    }
#endif
    set->epoll_fd = fd;
    set->events = apr_palloc(p, size * sizeof(struct epoll_event));
    set->wakeup_pipe = wakeup_pipe;
    set->wakeup_set = wakeup_set;

    *ret_set = set;
    return APR_SUCCESS;
}

static void epoll_set_cleanup(epoll_set_t *set)
{
    close(set->epoll_fd);
}

/* Replace the registration of fd by ev.  EPOLL_CTL_MOD can neither modify
 * an exclusive registration nor make one exclusive.
 */
static int epoll_set_replace(epoll_set_t *set, int fd, struct epoll_event *ev)
{
    struct epoll_event del = { 0 }; /* needed by kernels < 2.6.9 */

    (void)epoll_ctl(set->epoll_fd, EPOLL_CTL_DEL, fd, &del);
    return epoll_ctl(set->epoll_fd, EPOLL_CTL_ADD, fd, ev);
}

/* Modify the registration of fd to ev.  The events are valid (see
 * get_epoll_event()), so EINVAL means an exclusive registration, replaced
 * then.
 */
static int epoll_set_mod(epoll_set_t *set, int fd, struct epoll_event *ev)
{
    int ret = epoll_ctl(set->epoll_fd, EPOLL_CTL_MOD, fd, ev);

    if (ret != 0 && errno == EINVAL) {
        ret = epoll_set_replace(set, fd, ev);
    }
    return ret;
}

/* Add the descriptor fd requesting reqevents with data, or replace its
 * events if it is registered already.
 */
static apr_status_t epoll_set_add(epoll_set_t *set, int fd,
                                  apr_int16_t reqevents, epoll_data_t data)
{
    int ret, excl = EPOLL_SET_EXCL(reqevents);
    struct epoll_event ev = { 0 };

    ev.data = data;
    ev.events = get_epoll_event(reqevents);

    if (excl || !(reqevents & (APR_POLLONESHOT | APR_POLLET))) {
        /* The remove deletes a level-triggered or exclusive descriptor, so
         * add it.  If it is registered already, added again or left
         * registered by an earlier one-shot or edge-triggered add, modify
         * it, or replace it to make it exclusive, which EPOLL_CTL_MOD can't.
         */
        ret = epoll_ctl(set->epoll_fd, EPOLL_CTL_ADD, fd, &ev);
        if (ret != 0 && errno == EEXIST) {
            ret = excl ? epoll_set_replace(set, fd, &ev)
                       : epoll_set_mod(set, fd, &ev);
        }
    }
    else {
        /* The remove disarms a one-shot or edge-triggered descriptor but
         * leaves it registered, so modify it, or add it if it is not
         * registered yet.
         */
        ret = epoll_set_mod(set, fd, &ev);
        if (ret != 0 && errno == ENOENT) {
            ret = epoll_ctl(set->epoll_fd, EPOLL_CTL_ADD, fd, &ev);
        }
    }

    return (ret == 0) ? APR_SUCCESS : apr_get_netos_error();
}

/* Remove the descriptor fd added with reqevents.  One-shot and
 * edge-triggered descriptors are disarmed but stay registered, and the next
 * add re-arms them with EPOLL_CTL_MOD.  Until then they report only the
 * events always reported (ERR/HUP), at most once, with data for the poll to
 * ignore them.  Exclusive ones are deleted, as the level-triggered ones.
 */
static apr_status_t epoll_set_remove(epoll_set_t *set, int fd,
                                     apr_int16_t reqevents, epoll_data_t data)
{
    int ret, excl = EPOLL_SET_EXCL(reqevents);
    struct epoll_event ev = { 0 };

    if (excl || !(reqevents & (APR_POLLONESHOT | APR_POLLET))) {
        /* While epoll_event is ignored by EPOLL_CTL_DEL, it must
         * be passed with kernel < 2.6.9.
         */
        ret = epoll_ctl(set->epoll_fd, EPOLL_CTL_DEL, fd, &ev);
    }
    else {
        /* Disarm with EPOLLONESHOT, so that the events always reported
         * (ERR/HUP) fire at most once, rather than once per edge.
         */
        ev.data = data;
        ev.events = EPOLLONESHOT;
        ret = epoll_ctl(set->epoll_fd, EPOLL_CTL_MOD, fd, &ev);
    }

    return (ret == 0) ? APR_SUCCESS : APR_NOTFOUND;
}

/* Wait for at most nevents events, with a timeout in microseconds, negative
 * for none.  The events go to events and their number to *num, else it
 * returns APR_TIMEUP or the error.  epoll_pwait2() is precise to the
 * microsecond where available.  epoll_wait() takes milliseconds, so the
 * timeout is rounded up.
 */
static apr_status_t epoll_set_wait(epoll_set_t *set,
                                   struct epoll_event *events, int nevents,
                                   apr_interval_time_t timeout, int *num)
{
    int ret;
#if defined(HAVE_EPOLL_PWAIT2)
    struct timespec ts, *tsp = poll_timespec(timeout, &ts);

    ret = epoll_pwait2(set->epoll_fd, events, nevents, tsp, NULL);
#else
    if (timeout > 0) {
        /* convert microseconds to milliseconds (round up) */
        timeout = (timeout + 999) / 1000;
    }
    ret = epoll_wait(set->epoll_fd, events, nevents, (int)timeout);
#endif
    if (ret < 0) {
        *num = 0;
        return apr_get_netos_error();
    }
    *num = ret;
    return (ret > 0) ? APR_SUCCESS : APR_TIMEUP;
}

/* Whether the descriptor d is the wakeup pipe */
static APR_INLINE int epoll_set_is_wakeup(epoll_set_t *set,
                                          const apr_pollfd_t *d)
{
    return (set->wakeup_pipe
            && d->desc_type == APR_POLL_FILE
            && d->desc.f == set->wakeup_pipe[0]);
}

static APR_INLINE void epoll_set_drain_wakeup(epoll_set_t *set)
{
    apr_poll_drain_wakeup_pipe(set->wakeup_set, set->wakeup_pipe);
}

struct apr_pollset_private_t
{
    epoll_set_t *set;
    apr_pollfd_t *result_set;
    /* A ring containing all of the pollfd_t that are active */
    struct pfd_ring_t query_ring;
    /* A ring of pollfd_t that have been used, and then _remove()'d */
    struct pfd_ring_t free_ring;
    /* A ring of pollfd_t where rings that have been _remove()`ed but
        might still be inside a _poll() */
    struct pfd_ring_t dead_ring;
};

static apr_status_t impl_pollset_cleanup(apr_pollset_t *pollset)
{
    epoll_set_cleanup(pollset->p->set);
    return APR_SUCCESS;
}


static apr_status_t impl_pollset_create(apr_pollset_t *pollset,
                                        apr_uint32_t size,
                                        apr_pool_t *p,
                                        apr_uint32_t flags)
{
    apr_status_t rv;

#if !APR_HAS_THREADS
    if (flags & APR_POLLSET_THREADSAFE) {
        pollset->p = NULL;
        return APR_ENOTIMPL;
    }
#endif
    pollset->p = apr_pcalloc(p, sizeof(apr_pollset_private_t));
    /* Locked for a copying pollset's rings (a NOCOPY one has none) */
    rv = epoll_set_create(&pollset->p->set, size, p,
                          (flags & APR_POLLSET_WAKEABLE) ? pollset->wakeup_pipe : NULL,
                          &pollset->wakeup_set,
                          (flags & APR_POLLSET_THREADSAFE)
                          && !(flags & APR_POLLSET_NOCOPY));
    if (rv != APR_SUCCESS) {
        pollset->p = NULL;
        return rv;
    }
    pollset->p->result_set = apr_palloc(p, size * sizeof(apr_pollfd_t));

    if (!(flags & APR_POLLSET_NOCOPY)) {
        APR_RING_INIT(&pollset->p->query_ring, pfd_elem_t, link);
        APR_RING_INIT(&pollset->p->free_ring, pfd_elem_t, link);
        APR_RING_INIT(&pollset->p->dead_ring, pfd_elem_t, link);
    }
    return APR_SUCCESS;
}

static apr_status_t impl_pollset_add(apr_pollset_t *pollset,
                                     const apr_pollfd_t *descriptor)
{
    epoll_set_t *set = pollset->p->set;
    epoll_data_t data;
    pfd_elem_t *elem = NULL;
    int reused = 0;
    apr_status_t rv;

    if (pollset->flags & APR_POLLSET_NOCOPY) {
        data.ptr = (void *)descriptor;
    }
    else {
        epoll_set_lock(set);

        /* A descriptor added again without a remove, one-shot (disarmed),
         * edge-triggered or one-shot before, is still registered, its
         * element reused rather than leaked
         */
        elem = pfd_ring_take(&(pollset->p->query_ring), descriptor);
        reused = (elem != NULL);
        if (!elem) {
            elem = pfd_ring_get(&(pollset->p->free_ring), pollset->pool);
        }
        elem->pfd = *descriptor;
        data.ptr = elem;
    }

    rv = epoll_set_add(set, poll_desc_fd(descriptor), descriptor->reqevents,
                       data);

    if (!(pollset->flags & APR_POLLSET_NOCOPY)) {
        if (rv != APR_SUCCESS && !reused) {
            APR_RING_INSERT_TAIL(&(pollset->p->free_ring), elem, pfd_elem_t, link);
        }
        else {
            APR_RING_INSERT_TAIL(&(pollset->p->query_ring), elem, pfd_elem_t, link);
        }
        epoll_set_unlock(set);
    }

    return rv;
}

static apr_status_t impl_pollset_remove(apr_pollset_t *pollset,
                                        const apr_pollfd_t *descriptor)
{
    epoll_set_t *set = pollset->p->set;
    epoll_data_t data;
    pfd_elem_t *ep;
    apr_status_t rv;

    /* The polls ignore a disarmed descriptor by its NULL data.  A copying
     * pollset's element still goes to the dead ring below.
     */
    data.ptr = NULL;
    rv = epoll_set_remove(set, poll_desc_fd(descriptor),
                          descriptor->reqevents, data);

    if (!(pollset->flags & APR_POLLSET_NOCOPY)) {
        epoll_set_lock(set);

        ep = pfd_ring_take(&(pollset->p->query_ring), descriptor);
        if (ep) {
            APR_RING_INSERT_TAIL(&(pollset->p->dead_ring), ep, pfd_elem_t, link);
        }

        epoll_set_unlock(set);
    }

    return rv;
}

static apr_status_t impl_pollset_poll(apr_pollset_t *pollset,
                                           apr_interval_time_t timeout,
                                           apr_int32_t *num,
                                           const apr_pollfd_t **descriptors)
{
    epoll_set_t *set = pollset->p->set;
    apr_status_t rv;
    int ret;

    *num = 0;

    rv = epoll_set_wait(set, set->events, pollset->nalloc, timeout, &ret);

    /* A copying pollset's elements are copied with the lock held, so that
     * an add re-arming a one-shot descriptor doesn't rewrite one meanwhile,
     * nor does another poller recycle one from the dead ring.
     */
    epoll_set_lock(set);
    if (rv == APR_SUCCESS) {
        int i, j;
        const apr_pollfd_t *fdptr;

        for (i = 0, j = 0; i < ret; i++) {
            void *ptr = set->events[i].data.ptr;

            if (!ptr) {
                continue; /* disarmed (ERR/HUP) */
            }
            if (pollset->flags & APR_POLLSET_NOCOPY) {
                fdptr = (apr_pollfd_t *)ptr;
            }
            else {
                fdptr = &(((pfd_elem_t *)ptr)->pfd);
            }
            /* Check if the polled descriptor is our
             * wakeup pipe. In that case do not put it result set.
             */
            if (epoll_set_is_wakeup(set, fdptr)) {
                epoll_set_drain_wakeup(set);
                rv = APR_EINTR;
            }
            else {
                pollset->p->result_set[j] = *fdptr;
                pollset->p->result_set[j].rtnevents =
                    get_epoll_revent(set->events[i].events);
                j++;
            }
        }
        if (((*num) = j)) { /* any event besides wakeup pipe? */
            rv = APR_SUCCESS;

            if (descriptors) {
                *descriptors = pollset->p->result_set;
            }
        }
    }

    if (!(pollset->flags & APR_POLLSET_NOCOPY)) {
        /* Shift all PFDs in the Dead Ring to the Free Ring */
        APR_RING_CONCAT(&(pollset->p->free_ring), &(pollset->p->dead_ring), pfd_elem_t, link);
    }
    epoll_set_unlock(set);

    return rv;
}

/* apr_pollset_poller_poll(): the events and results in the poller's arrays
 * (a NOCOPY pollset's data.ptr are the caller's descriptors), the wakeup pipe
 * drained.
 */
static apr_status_t impl_pollset_poller_create(apr_pollset_poller_t *poller,
                                               apr_pool_t *p)
{
    poller->buf = apr_palloc(p, poller->max * sizeof(struct epoll_event));
    return APR_SUCCESS;
}

static apr_status_t impl_pollset_poller_poll(apr_pollset_poller_t *poller,
                                             apr_interval_time_t timeout,
                                             apr_int32_t *num)
{
    epoll_set_t *set = poller->pollset->p->set;
    apr_pollfd_t *results = poller->results;
    struct epoll_event *events = poller->buf;
    apr_status_t rv;
    int ret, i, j, woken = 0;

    *num = 0;

    rv = epoll_set_wait(set, events, poller->max, timeout, &ret);
    if (rv != APR_SUCCESS) {
        return rv;
    }

    for (i = 0, j = 0; i < ret; i++) {
        const apr_pollfd_t *fdptr = events[i].data.ptr;
        if (!fdptr) {
            continue; /* disarmed (ERR/HUP) */
        }
        if (epoll_set_is_wakeup(set, fdptr)) {
            epoll_set_drain_wakeup(set);
            woken = 1;
            continue;
        }
        results[j] = *fdptr;
        results[j].rtnevents = get_epoll_revent(events[i].events);
        j++;
    }

    *num = j;
    /* EINTR for the wakeup alone, SUCCESS with no descriptor for the events
     * of disarmed descriptors
     */
    return (j || !woken) ? APR_SUCCESS : APR_EINTR;
}

/* The reqevents honored (apr_poll_method_options()) */
#ifdef EPOLLEXCLUSIVE
#define EPOLL_OPTIONS_EXCL APR_POLLEXCL
#else
#define EPOLL_OPTIONS_EXCL 0
#endif
#ifdef EPOLLRDHUP
#define EPOLL_OPTIONS_RDHUP APR_POLLRDHUP
#else
#define EPOLL_OPTIONS_RDHUP 0
#endif
#define EPOLL_OPTIONS (APR_POLLIN | APR_POLLPRI | APR_POLLOUT \
                       | APR_POLLONESHOT | APR_POLLET \
                       | EPOLL_OPTIONS_EXCL | EPOLL_OPTIONS_RDHUP)

static const apr_pollset_provider_t impl = {
    impl_pollset_create,
    impl_pollset_add,
    impl_pollset_remove,
    impl_pollset_poll,
    NULL,
    impl_pollset_poller_create,
    impl_pollset_poller_poll,
    impl_pollset_cleanup,
    "epoll",
    APR_POLLSET_EPOLL,
    EPOLL_OPTIONS
};

const apr_pollset_provider_t *const apr_pollset_provider_epoll = &impl;

/* The pollcb's descriptors are kept in the slots of apr_arch_poll_slots.h,
 * found by their fd, so that an add, a remove and the check of a reported
 * event each find theirs at once.  The epoll event of a descriptor carries
 * its fd and the stamp of its add, and a callback runs only if the slot
 * still holds that stamp.  So a descriptor removed or added again since it
 * was reported is not called back with that report, and the caller's
 * apr_pollfd_t is never read once removed.  The kernel reports each fd with
 * the data of its last add, so only the batch being called back can be
 * stale.  A stale event could pass for a valid one only if its page got
 * exactly 2^32 adds while its batch was called back.
 */
typedef pollcb_slot_t epoll_cb_slot_t;

struct epoll_cb_t {
    epoll_set_t *set;           /* its lock for the slots too */
    pollcb_slots_t slots;
    /* apr_pollcb_poll() is calling back.  It needs no lock since only the
     * polling thread, where the callbacks run, sets, clears and reads it.
     * It doesn't detect concurrent polls, which the contract forbids.
     */
    int in_callbacks;
#if APR_HAS_THREADS
    apr_thread_cond_t *called;  /* the callback of calling returned */
    apr_os_thread_t poller;     /* the thread calling back */
    int calling;                /* the fd called back, -1 if none */
    const void *calling_obj;    /* its socket or file */
    int drop;                   /* a remover waits for calling's callback */
    int readded;                /* calling's callback added it back */
    apr_uint32_t ncalled;       /* callbacks returned (wraps) */
#endif
};

/* The epoll data of the add of fd with stamp */
#define EPOLL_CB_DATA(fd, stamp) \
    (((apr_uint64_t)(stamp) << 32) | (apr_uint32_t)(fd))

/* The slot of the event ev if still the add reported, else NULL */
static APR_INLINE epoll_cb_slot_t *epoll_cb_slot(epoll_cb_t *cb,
                                                 const struct epoll_event *ev)
{
    apr_uint32_t fd = (apr_uint32_t)ev->data.u64;
    apr_uint32_t stamp = (apr_uint32_t)(ev->data.u64 >> 32);
    epoll_cb_slot_t *slot = pollcb_slot_find(&cb->slots, fd);

    if (slot && slot->stamp == stamp) {
        return slot;
    }
    return NULL;
}

/* The fd of the event ev */
#define EPOLL_CB_FD(ev) ((int)(apr_uint32_t)(ev)->data.u64)

/* Take the descriptor of the slot of fd out of the epoll set and free the
 * slot, which can't be used after this.  The events of a disarmed
 * descriptor carry the freed slot's stamp, so impl_pollcb_poll() ignores
 * them.
 */
static apr_status_t epoll_cb_unregister(epoll_cb_t *cb, epoll_cb_slot_t *slot,
                                        int fd)
{
    epoll_data_t data;
    apr_status_t rv;

    data.u64 = EPOLL_CB_DATA(fd, slot->stamp);
    rv = epoll_set_remove(cb->set, fd, slot->reqevents, data);
    pollcb_slot_put(&cb->slots, fd);
    return rv;
}

#if APR_HAS_THREADS
/* Under the lock, mark fd (of pfd) as being called back by this thread */
static void epoll_cb_calling(epoll_cb_t *cb, int fd, const apr_pollfd_t *pfd)
{
    cb->calling = fd;
    cb->calling_obj = poll_desc_obj(pfd);
    cb->poller = apr_os_thread_current();
}

/* Under the lock, after the callback of cb->calling.  If a remover waits for
 * it, remove the descriptor again if the callback itself added it back, then
 * wake up the remover.  Another descriptor of that fd, added by another
 * thread once the callback closed the first, stays.
 */
static void epoll_cb_called(epoll_cb_t *cb)
{
    if (cb->drop) {
        epoll_cb_slot_t *slot = pollcb_slot_find(&cb->slots, cb->calling);

        if (slot && cb->readded) {
            epoll_cb_unregister(cb, slot, cb->calling);
        }
        cb->drop = 0;
        apr_thread_cond_broadcast(cb->called);
    }
    cb->readded = 0;
    cb->calling = -1;
    cb->calling_obj = NULL;
    cb->ncalled++;
}

/* Under the lock, an add of fd (of pfd).  Note whether the callback of fd
 * adds its socket or file back, for epoll_cb_called().  Another one opened
 * on the same fd by the callback is not.
 */
static void epoll_cb_adding(epoll_cb_t *cb, int fd, const apr_pollfd_t *pfd)
{
    if (fd == cb->calling) {
        cb->readded = (poll_desc_obj(pfd) == cb->calling_obj
                       && apr_os_thread_equal(cb->poller,
                                              apr_os_thread_current()));
    }
}

/* Under the lock, wait for the callback of fd running in another thread,
 * which removes the descriptor again (epoll_cb_called()).  A callback
 * doesn't wait for itself.  Only the callback running now is waited for,
 * since a later callback of fd is for a descriptor added since.
 */
static void epoll_cb_wait_called(epoll_cb_t *cb, int fd)
{
    apr_uint32_t ncalled = cb->ncalled;

    while (cb->calling == fd && cb->ncalled == ncalled
           && !apr_os_thread_equal(cb->poller, apr_os_thread_current())) {
        cb->drop = 1;
        apr_thread_cond_wait(cb->called, cb->set->lock);
    }
}
#else
#define epoll_cb_calling(cb, fd, pfd) do { } while (0)
#define epoll_cb_called(cb)          do { } while (0)
#define epoll_cb_adding(cb, fd, pfd)  do { } while (0)
#define epoll_cb_wait_called(cb, fd) do { } while (0)
#endif

/* After a callback's error, re-arm the one-shot or edge-triggered
 * descriptor of the event ev not called back, if still the add reported.
 * This report disarmed it or consumed its edge, so it would not be reported
 * again otherwise.  The add reports it again if ready.
 */
static void epoll_cb_rearm(epoll_cb_t *cb, const struct epoll_event *ev)
{
    epoll_cb_slot_t *slot = epoll_cb_slot(cb, ev);

    if (slot && (slot->reqevents & (APR_POLLONESHOT | APR_POLLET))) {
        /* An error is ignored.  Only the add after the delete of an
         * exclusive descriptor could fail, on memory, and the caller gets
         * the callback's error already.
         */
        epoll_set_add(cb->set, EPOLL_CB_FD(ev), slot->reqevents, ev->data);
    }
}

static apr_status_t impl_pollcb_cleanup(apr_pollcb_t *pollcb)
{
    epoll_set_cleanup(pollcb->pollset.epoll->set);
    return APR_SUCCESS;
}

static apr_status_t impl_pollcb_create(apr_pollcb_t *pollcb,
                                       apr_uint32_t size,
                                       apr_pool_t *p,
                                       apr_uint32_t flags)
{
    epoll_cb_t *cb;
    apr_status_t rv;

    cb = apr_pcalloc(p, sizeof(*cb));
    /* Always locked: adds and removes may come from any thread */
    rv = epoll_set_create(&cb->set, size, p,
                          (flags & APR_POLLSET_WAKEABLE) ? pollcb->wakeup_pipe : NULL,
                          &pollcb->wakeup_set, 1);
    if (rv != APR_SUCCESS) {
        return rv;
    }
#if APR_HAS_THREADS
    rv = apr_thread_cond_create(&cb->called, p);
    if (rv != APR_SUCCESS) {
        epoll_set_cleanup(cb->set);
        return rv;
    }
    cb->calling = -1;
#endif
    apr_pool_cleanup_register(p, &cb->slots, pollcb_slots_cleanup,
                              apr_pool_cleanup_null);

    pollcb->pollset.epoll = cb;

    return APR_SUCCESS;
}

static apr_status_t impl_pollcb_add(apr_pollcb_t *pollcb,
                                    apr_pollfd_t *descriptor)
{
    epoll_cb_t *cb = pollcb->pollset.epoll;
    apr_int16_t reqevents = descriptor->reqevents;
    int fd = poll_desc_fd(descriptor);
    epoll_cb_slot_t *slot;
    epoll_data_t data;
    apr_status_t rv;

    if (fd < 0) {
        return APR_EBADF;
    }

    epoll_set_lock(cb->set);

    if ((rv = pollcb_slot_get(&cb->slots, fd, &slot)) != APR_SUCCESS) {
        epoll_set_unlock(cb->set);
        return rv;
    }

    data.u64 = EPOLL_CB_DATA(fd, slot->stamp + 1);
    rv = epoll_set_add(cb->set, fd, reqevents, data);
    if (rv != APR_SUCCESS) {
        if (!slot->pfd) {
            pollcb_slot_put(&cb->slots, fd); /* frees an unused page */
        }
    }
    else {
        epoll_cb_adding(cb, fd, descriptor);
        pollcb_slot_set(&cb->slots, fd, descriptor, reqevents);
    }

    epoll_set_unlock(cb->set);

    return rv;
}

static apr_status_t impl_pollcb_remove(apr_pollcb_t *pollcb,
                                       apr_pollfd_t *descriptor)
{
    epoll_cb_t *cb = pollcb->pollset.epoll;
    apr_status_t rv = APR_NOTFOUND;
    /* Read once: the descriptor may change once its callback returns */
    int fd = poll_desc_fd(descriptor);
    epoll_cb_slot_t *slot;

    if (fd < 0) {
        return APR_NOTFOUND;
    }

    epoll_set_lock(cb->set);

    slot = pollcb_slot_find(&cb->slots, fd);
    if (slot) {
        rv = epoll_cb_unregister(cb, slot, fd);
    }
    epoll_cb_wait_called(cb, fd);

    epoll_set_unlock(cb->set);

    return rv;
}

static apr_status_t impl_pollcb_poll(apr_pollcb_t *pollcb,
                                     apr_interval_time_t timeout,
                                     apr_pollcb_cb_t func,
                                     void *baton)
{
    epoll_cb_t *cb = pollcb->pollset.epoll;
    struct epoll_event *events = cb->set->events;
    apr_status_t rv;
    int ret, i, woken = 0;

    /* Not from a callback: the batch being called back would be
     * overwritten
     */
    if (cb->in_callbacks) {
        return APR_EINVAL;
    }

    rv = epoll_set_wait(cb->set, events, pollcb->nalloc, timeout, &ret);
    if (rv != APR_SUCCESS) {
        return rv;
    }

    cb->in_callbacks = 1;
    epoll_set_lock(cb->set);

    for (i = 0; i < ret; i++) {
        epoll_cb_slot_t *slot = epoll_cb_slot(cb, &events[i]);
        apr_pollfd_t *pollfd;

        if (!slot) {
            continue; /* removed or added again since, or disarmed */
        }
        pollfd = slot->pfd;
        if (epoll_set_is_wakeup(cb->set, pollfd)) {
            /* APR_EINTR once the batch is called back.  After a callback's
             * error, the wakeup stays for the next call.
             */
            woken = 1;
            continue;
        }
        pollfd->rtnevents = get_epoll_revent(events[i].events);
        epoll_cb_calling(cb, EPOLL_CB_FD(&events[i]), pollfd);

        epoll_set_unlock(cb->set);
        rv = func(baton, pollfd);
        epoll_set_lock(cb->set);

        epoll_cb_called(cb);
        if (rv != APR_SUCCESS) {
            /* The rest of the batch is for the next call */
            while (++i < ret) {
                epoll_cb_rearm(cb, &events[i]);
            }
            break;
        }
    }

    epoll_set_unlock(cb->set);
    cb->in_callbacks = 0;

    if (woken && rv == APR_SUCCESS) {
        epoll_set_drain_wakeup(cb->set);
        rv = APR_EINTR;
    }
    return rv;
}

static const apr_pollcb_provider_t impl_cb = {
    impl_pollcb_create,
    impl_pollcb_add,
    impl_pollcb_remove,
    impl_pollcb_poll,
    NULL,
    impl_pollcb_cleanup,
    "epoll",
    APR_POLLSET_EPOLL,
    EPOLL_OPTIONS
};

const apr_pollcb_provider_t *const apr_pollcb_provider_epoll = &impl_cb;

#endif /* HAVE_EPOLL */
