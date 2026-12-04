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

#ifdef HAVE_KQUEUE

#include "apr_arch_poll_slots.h"

/* APR_POLLONESHOT: EV_DISPATCH disables the filter once returned, keeping it
 * registered for the next EV_ADD|EV_ENABLE; EV_ONESHOT (deleted once
 * returned, re-added by the next EV_ADD) where EV_DISPATCH is missing.
 */
#ifdef EV_DISPATCH
#define KQUEUE_ONESHOT (EV_ENABLE | EV_DISPATCH)
#else
#define KQUEUE_ONESHOT EV_ONESHOT
#endif

/* APR_POLLET: EV_CLEAR resets the filter's state once returned, so it's
 * returned again only on a new condition.
 */
static apr_uint16_t get_kqueue_add_flags(apr_int16_t reqevents)
{
    if (reqevents & APR_POLLONESHOT) {
        return EV_ADD | KQUEUE_ONESHOT;
    }
    if (reqevents & APR_POLLET) {
        return EV_ADD | EV_ENABLE | EV_CLEAR;
    }
    return EV_ADD;
}

/* Queue a delete with EV_RECEIPT, else submit it alone (see kqueue_set_add()) */
#ifdef EV_RECEIPT
#define KQUEUE_DEL_NEXT(kq, changes, n) ((n)++)
#else
#define KQUEUE_DEL_NEXT(kq, changes, n) \
    ((void)kevent((kq), &(changes)[(n)], 1, NULL, 0, NULL))
#endif

/* What a pollset and a pollcb share.  It holds the kqueue, the rules to add
 * and remove its descriptors' filters, the wait and the wakeup.  Each keeps
 * its own descriptors beside it.  A copying pollset keeps elements, a NOCOPY
 * pollset passes the caller's apr_pollfd_t in the udata, and the pollcb
 * keeps slots (apr_arch_poll_slots.h).
 */
struct kqueue_set_t {
    int kqueue_fd;
    /* The polls' (nevents), not the pollers'.  APR_POLLIN and APR_POLLOUT
     * are reported by different filters, so there are two per descriptor.
     */
    struct kevent *events;
    int nevents;
    /* The pollset's or pollcb's wakeup pipe, NULL if not APR_POLLSET_WAKEABLE */
    apr_file_t **wakeup_pipe;
    volatile apr_uint32_t *wakeup_set;
#if APR_HAS_THREADS
    /* The lock of what the pollset or pollcb keeps beside the kqueue, if it
     * needs one, else NULL.  The kqueue itself is thread-safe.
     */
    apr_thread_mutex_t *lock;
#endif
};

#if APR_HAS_THREADS
#define kqueue_set_lock(set) do { \
    if ((set)->lock) { \
        apr_thread_mutex_lock((set)->lock); \
    } \
} while (0)
#define kqueue_set_unlock(set) do { \
    if ((set)->lock) { \
        apr_thread_mutex_unlock((set)->lock); \
    } \
} while (0)
#else
#define kqueue_set_lock(set)   do { } while (0)
#define kqueue_set_unlock(set) do { } while (0)
#endif

/* Create the set of a pollset or a pollcb of size descriptors, with its
 * wakeup pipe if wakeable (else NULL), and a lock if locked.
 */
static apr_status_t kqueue_set_create(kqueue_set_t **ret_set, apr_uint32_t size,
                                      apr_pool_t *p, apr_file_t **wakeup_pipe,
                                      volatile apr_uint32_t *wakeup_set,
                                      int locked)
{
    kqueue_set_t *set;
    int fd, fd_flags;

    fd = kqueue();
    if (fd < 0) {
        return apr_get_netos_error();
    }
    if ((fd_flags = fcntl(fd, F_GETFD)) == -1
        || fcntl(fd, F_SETFD, fd_flags | FD_CLOEXEC) == -1) {
        apr_status_t rv = errno;

        close(fd);
        return rv;
    }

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
    set->kqueue_fd = fd;
    set->nevents = 2 * size;
    set->events = apr_palloc(p, set->nevents * sizeof(struct kevent));
    set->wakeup_pipe = wakeup_pipe;
    set->wakeup_set = wakeup_set;

    *ret_set = set;
    return APR_SUCCESS;
}

static void kqueue_set_cleanup(kqueue_set_t *set)
{
    close(set->kqueue_fd);
}

/* Delete the filter of fd added by a failed kqueue_set_add(), which must
 * not stay registered with the udata of an add that failed
 */
static void kqueue_set_undo_add(int kq, apr_os_sock_t fd, int filter)
{
    struct kevent change;

    EV_SET(&change, fd, filter, EV_DELETE, 0, 0, NULL);
    (void)kevent(kq, &change, 1, NULL, 0, NULL);
}

/* Add the filters of fd for reqevents with udata, or add it again.  Another
 * add changes its events and re-arms a one-shot or edge-triggered
 * descriptor, as EPOLL_CTL_MOD does with epoll.  So:
 * - A filter of an event not requested anymore is deleted.  Else it would
 *   stay armed with this udata, which its caller may then reuse or free.
 * - EV_ADD on an existing filter only changes its udata and enables it,
 *   keeping the flags it was created with (EV_DISPATCH, EV_CLEAR), so the
 *   filters of an edge-triggered descriptor are deleted first (e.g. it was
 *   one-shot before).
 * A delete fails with ENOENT for a filter not registered, which mustn't stop
 * the adds: with EV_RECEIPT all the changes go in one kevent() call, each
 * reporting its own result (no pending event returned), the deletes' ENOENT
 * ignored; without it a failing change may stop the following ones, so each
 * delete is submitted alone before the adds (KQUEUE_DEL_NEXT()).
 */
static apr_status_t kqueue_set_add(kqueue_set_t *set, apr_os_sock_t fd,
                                   apr_int16_t reqevents, void *udata)
{
    int kq = set->kqueue_fd;
    struct kevent changes[4];
    apr_uint16_t flags = get_kqueue_add_flags(reqevents);
    int n = 0, first_add;

    if (reqevents & (APR_POLLET | APR_POLLONESHOT)) {
        int et = (reqevents & APR_POLLET) != 0;
#ifdef EV_RECEIPT
        apr_uint16_t del = EV_DELETE | EV_RECEIPT;
        flags |= EV_RECEIPT;
#else
        apr_uint16_t del = EV_DELETE;
#endif
        if (et || !(reqevents & APR_POLLIN)) {
            EV_SET(&changes[n], fd, EVFILT_READ, del, 0, 0, NULL);
            KQUEUE_DEL_NEXT(kq, changes, n);
        }
        if (et || !(reqevents & APR_POLLOUT)) {
            EV_SET(&changes[n], fd, EVFILT_WRITE, del, 0, 0, NULL);
            KQUEUE_DEL_NEXT(kq, changes, n);
        }
    }
    first_add = n;
    if (reqevents & APR_POLLIN) {
        EV_SET(&changes[n], fd, EVFILT_READ, flags, 0, 0, udata);
        n++;
    }
    if (reqevents & APR_POLLOUT) {
        EV_SET(&changes[n], fd, EVFILT_WRITE, flags, 0, 0, udata);
        n++;
    }
    if (n == 0) {
        return APR_SUCCESS;
    }

#ifdef EV_RECEIPT
    if (flags & EV_RECEIPT) {
        struct kevent receipts[4];
        apr_status_t rv = APR_SUCCESS;
        int i, ret = kevent(kq, changes, n, receipts, n, NULL);
        if (ret < 0) {
            return apr_get_netos_error();
        }
        /* One receipt per change, in order, its flags being EV_ERROR only */
        for (i = 0; i < ret && rv == APR_SUCCESS; i++) {
            if ((receipts[i].flags & EV_ERROR) && receipts[i].data
                && !(i < first_add && receipts[i].data == ENOENT)) {
                rv = (apr_status_t)receipts[i].data;
            }
        }
        if (rv != APR_SUCCESS) {
            for (i = first_add; i < ret; i++) {
                if (!((receipts[i].flags & EV_ERROR) && receipts[i].data)) {
                    kqueue_set_undo_add(kq, fd, changes[i].filter);
                }
            }
        }
        return rv;
    }
#endif
    if (kevent(kq, changes, n, NULL, 0, NULL) < 0) {
        apr_status_t rv = apr_get_netos_error();
        int i;

        /* Which adds were made before the failing change is unknown */
        for (i = first_add; i < n; i++) {
            kqueue_set_undo_add(kq, fd, changes[i].filter);
        }
        return rv;
    }
    return APR_SUCCESS;
}

/* Remove the descriptor fd added with reqevents.  Delete each of its
 * filters, even when the other one is not registered anymore, so that none
 * stays with the udata of the removed descriptor.  Where EV_DISPATCH is
 * missing, an EV_ONESHOT filter is deleted once returned.  Return
 * APR_NOTFOUND if no filter was registered.
 */
static apr_status_t kqueue_set_remove(kqueue_set_t *set, apr_os_sock_t fd,
                                      apr_int16_t reqevents)
{
    struct kevent changes[2];
#ifdef EV_RECEIPT
    struct kevent receipts[2];
    apr_uint16_t del = EV_DELETE | EV_RECEIPT;
#else
    apr_uint16_t del = EV_DELETE;
#endif
    int i, n = 0, found = 0;

    if (reqevents & APR_POLLIN) {
        EV_SET(&changes[n], fd, EVFILT_READ, del, 0, 0, NULL);
        n++;
    }
    if (reqevents & APR_POLLOUT) {
        EV_SET(&changes[n], fd, EVFILT_WRITE, del, 0, 0, NULL);
        n++;
    }

#ifdef EV_RECEIPT
    /* One receipt per change, in order, each with its own result */
    n = (n) ? kevent(set->kqueue_fd, changes, n, receipts, n, NULL) : 0;
    for (i = 0; i < n; i++) {
        if (!(receipts[i].flags & EV_ERROR) || !receipts[i].data) {
            found = 1;
        }
    }
#else
    for (i = 0; i < n; i++) {
        if (kevent(set->kqueue_fd, &changes[i], 1, NULL, 0, NULL) == 0) {
            found = 1;
        }
    }
#endif

    return (found) ? APR_SUCCESS : APR_NOTFOUND;
}

/* Re-arm the filter (EVFILT_READ or EVFILT_WRITE) of fd added with
 * reqevents and udata, after it was returned.  A one-shot filter is then
 * disabled, or deleted where EV_DISPATCH is missing, and an edge-triggered
 * one is cleared.  EV_ADD enables or adds it again, and it is returned again
 * if ready.
 */
static apr_status_t kqueue_set_rearm(kqueue_set_t *set, apr_os_sock_t fd,
                                     int filter, apr_int16_t reqevents,
                                     void *udata)
{
    struct kevent change;

    EV_SET(&change, fd, filter, get_kqueue_add_flags(reqevents), 0, 0, udata);
    if (kevent(set->kqueue_fd, &change, 1, NULL, 0, NULL) < 0) {
        return apr_get_netos_error();
    }
    return APR_SUCCESS;
}

/* Wait for at most nevents events, with a timeout in microseconds, negative
 * for none.  The events go to events and their number to *num, else it
 * returns APR_TIMEUP or the error.
 */
static apr_status_t kqueue_set_wait(kqueue_set_t *set, struct kevent *events,
                                    int nevents, apr_interval_time_t timeout,
                                    int *num)
{
    struct timespec ts, *tsp = poll_timespec(timeout, &ts);
    int ret;

    ret = kevent(set->kqueue_fd, NULL, 0, events, nevents, tsp);
    if (ret < 0) {
        *num = 0;
        return apr_get_netos_error();
    }
    *num = ret;
    return (ret > 0) ? APR_SUCCESS : APR_TIMEUP;
}

/* Whether the descriptor d is the wakeup pipe */
static APR_INLINE int kqueue_set_is_wakeup(kqueue_set_t *set,
                                           const apr_pollfd_t *d)
{
    return (set->wakeup_pipe
            && d->desc_type == APR_POLL_FILE
            && d->desc.f == set->wakeup_pipe[0]);
}

static APR_INLINE void kqueue_set_drain_wakeup(kqueue_set_t *set)
{
    apr_poll_drain_wakeup_pipe(set->wakeup_set, set->wakeup_pipe);
}

/* EV_EOF: the peer shut down its writing side (read filter) or the
 * connection is closed (write filter), APR_POLLHUP either way, and
 * APR_POLLRDHUP too on the read filter when requested.
 */
static apr_int16_t get_kqueue_revent(apr_int16_t event, apr_int16_t flags,
                                     apr_int16_t reqevents)
{
    apr_int16_t rv = 0;

    if (event == EVFILT_READ)
        rv |= APR_POLLIN;
    else if (event == EVFILT_WRITE)
        rv |= APR_POLLOUT;
    if (flags & EV_EOF) {
        rv |= APR_POLLHUP;
        if (event == EVFILT_READ && (reqevents & APR_POLLRDHUP))
            rv |= APR_POLLRDHUP;
    }
    /* APR_POLLPRI, APR_POLLERR, and APR_POLLNVAL are not handled by this
     * implementation.
     * TODO: See if EV_ERROR + certain system errors in the returned data field
     * should map to APR_POLLNVAL.
     */
    return rv;
}

struct apr_pollset_private_t
{
    kqueue_set_t *set;
    apr_pollfd_t *result_set;
    /* A ring containing all of the pollfd_t that are active */
    struct pfd_ring_t query_ring;
    /* A ring of pollfd_t that have been used, and then _remove'd */
    struct pfd_ring_t free_ring;
    /* A ring of pollfd_t where rings that have been _remove'd but
       might still be inside a _poll */
    struct pfd_ring_t dead_ring;
};

static apr_status_t impl_pollset_cleanup(apr_pollset_t *pollset)
{
    kqueue_set_cleanup(pollset->p->set);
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
    rv = kqueue_set_create(&pollset->p->set, size, p,
                           (flags & APR_POLLSET_WAKEABLE) ? pollset->wakeup_pipe : NULL,
                           &pollset->wakeup_set,
                           (flags & APR_POLLSET_THREADSAFE)
                           && !(flags & APR_POLLSET_NOCOPY));
    if (rv != APR_SUCCESS) {
        pollset->p = NULL;
        return rv;
    }
    /* One result per filter, since APR_POLLIN and APR_POLLOUT of a
     * descriptor are not coalesced
     */
    pollset->p->result_set = apr_palloc(p, pollset->p->set->nevents *
                                           sizeof(apr_pollfd_t));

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
    kqueue_set_t *set = pollset->p->set;
    pfd_elem_t *elem = NULL;
    void *udata = (void *)descriptor;
    int reused = 0;
    apr_status_t rv;

    if (!(pollset->flags & APR_POLLSET_NOCOPY)) {
        kqueue_set_lock(set);

        if (descriptor->reqevents & (APR_POLLONESHOT | APR_POLLET)) {
            /* A one-shot (disarmed) or edge-triggered descriptor added again
             * is still registered, its element reused rather than leaked
             */
            elem = pfd_ring_take(&(pollset->p->query_ring), descriptor);
            reused = (elem != NULL);
        }
        if (!elem) {
            elem = pfd_ring_get(&(pollset->p->free_ring), pollset->pool);
        }
        elem->pfd = *descriptor;
        udata = elem;
    }

    rv = kqueue_set_add(set, poll_desc_fd(descriptor), descriptor->reqevents,
                        udata);

    if (!(pollset->flags & APR_POLLSET_NOCOPY)) {
        if (rv == APR_SUCCESS || reused) {
            APR_RING_INSERT_TAIL(&(pollset->p->query_ring), elem, pfd_elem_t, link);
        }
        else {
            APR_RING_INSERT_TAIL(&(pollset->p->free_ring), elem, pfd_elem_t, link);
        }
        kqueue_set_unlock(set);
    }

    return rv;
}

static apr_status_t impl_pollset_remove(apr_pollset_t *pollset,
                                        const apr_pollfd_t *descriptor)
{
    kqueue_set_t *set = pollset->p->set;
    pfd_elem_t *ep;
    apr_status_t rv;

    rv = kqueue_set_remove(set, poll_desc_fd(descriptor),
                           descriptor->reqevents);

    if (!(pollset->flags & APR_POLLSET_NOCOPY)) {
        kqueue_set_lock(set);

        ep = pfd_ring_take(&(pollset->p->query_ring), descriptor);
        if (ep) {
            APR_RING_INSERT_TAIL(&(pollset->p->dead_ring), ep, pfd_elem_t, link);
        }

        kqueue_set_unlock(set);
    }

    return rv;
}

static apr_status_t impl_pollset_poll(apr_pollset_t *pollset,
                                      apr_interval_time_t timeout,
                                      apr_int32_t *num,
                                      const apr_pollfd_t **descriptors)
{
    kqueue_set_t *set = pollset->p->set;
    apr_status_t rv;
    int ret;

    *num = 0;

    rv = kqueue_set_wait(set, set->events, set->nevents, timeout, &ret);

    /* A copying pollset's elements are copied with the lock held, so that
     * an add re-arming a one-shot descriptor doesn't rewrite one meanwhile,
     * nor does another poller recycle one from the dead ring.
     */
    kqueue_set_lock(set);
    if (rv == APR_SUCCESS) {
        int i, j;
        const apr_pollfd_t *fd;

        for (i = 0, j = 0; i < ret; i++) {
            if (pollset->flags & APR_POLLSET_NOCOPY) {
                fd = (apr_pollfd_t *)set->events[i].udata;
            }
            else {
                fd = &((pfd_elem_t *)set->events[i].udata)->pfd;
            }

            if (kqueue_set_is_wakeup(set, fd)) {
                kqueue_set_drain_wakeup(set);
                rv = APR_EINTR;
            }
            else {
                pollset->p->result_set[j] = *fd;
                pollset->p->result_set[j].rtnevents =
                        get_kqueue_revent(set->events[i].filter,
                                          set->events[i].flags,
                                          fd->reqevents);
                j++;
            }
        }
        if ((*num = j)) { /* any event besides wakeup pipe? */
            rv = APR_SUCCESS;
            if (descriptors) {
                *descriptors = pollset->p->result_set;
            }
        }
    }

    if (!(pollset->flags & APR_POLLSET_NOCOPY)) {
        /* Shift all PFDs in the Dead Ring to the Free Ring */
        APR_RING_CONCAT(&(pollset->p->free_ring), &(pollset->p->dead_ring),
                        pfd_elem_t, link);
    }
    kqueue_set_unlock(set);

    return rv;
}

/* apr_pollset_poller_poll(): the events and results in the poller's arrays
 * (a NOCOPY pollset's udata are the caller's descriptors), the wakeup pipe
 * drained.
 */
static apr_status_t impl_pollset_poller_create(apr_pollset_poller_t *poller,
                                               apr_pool_t *p)
{
    poller->buf = apr_palloc(p, poller->max * sizeof(struct kevent));
    return APR_SUCCESS;
}

static apr_status_t impl_pollset_poller_poll(apr_pollset_poller_t *poller,
                                             apr_interval_time_t timeout,
                                             apr_int32_t *num)
{
    kqueue_set_t *set = poller->pollset->p->set;
    apr_pollfd_t *results = poller->results;
    struct kevent *events = poller->buf;
    apr_status_t rv;
    int ret, i, j, woken = 0;

    *num = 0;

    rv = kqueue_set_wait(set, events, poller->max, timeout, &ret);
    if (rv != APR_SUCCESS) {
        return rv;
    }

    for (i = 0, j = 0; i < ret; i++) {
        const apr_pollfd_t *fd = (apr_pollfd_t *)events[i].udata;

        if (kqueue_set_is_wakeup(set, fd)) {
            kqueue_set_drain_wakeup(set);
            woken = 1;
            continue;
        }
        results[j] = *fd;
        results[j].rtnevents = get_kqueue_revent(events[i].filter,
                                                 events[i].flags,
                                                 fd->reqevents);
        j++;
    }

    *num = j;
    /* EINTR for the wakeup alone */
    return (j || !woken) ? APR_SUCCESS : APR_EINTR;
}

/* The reqevents honored (apr_poll_method_options()), APR_POLLPRI not */
#define KQUEUE_OPTIONS (APR_POLLIN | APR_POLLOUT | APR_POLLONESHOT \
                        | APR_POLLET | APR_POLLRDHUP)

static const apr_pollset_provider_t impl = {
    impl_pollset_create,
    impl_pollset_add,
    impl_pollset_remove,
    impl_pollset_poll,
    NULL,
    impl_pollset_poller_create,
    impl_pollset_poller_poll,
    impl_pollset_cleanup,
    "kqueue",
    APR_POLLSET_KQUEUE,
    KQUEUE_OPTIONS
};

const apr_pollset_provider_t *apr_pollset_provider_kqueue = &impl;

/* The pollcb's descriptors are kept in the slots of apr_arch_poll_slots.h,
 * found by their fd, so that an add, a remove and the check of a reported
 * event each find theirs at once.  The kernel reports the fd of an event
 * (ident), and its udata carries the stamp of the descriptor's add.  A
 * callback runs only if the slot still holds that stamp.  So a descriptor
 * removed or added again since it was reported is not called back with that
 * report, and the caller's apr_pollfd_t is never read once removed.  The
 * stamp has 32 bits, so it fits in the pointer-sized udata of every
 * platform.  The kernel reports each filter with the udata of its last add,
 * and a remove deletes the filters, so only the batch being called back can
 * be stale.  A stale event could pass for a valid one only if its page got
 * exactly 2^32 adds while its batch was called back.
 *
 * APR_POLLIN and APR_POLLOUT are separate filters, so a descriptor polled
 * for both may be reported twice in a batch, once per filter.  Each report
 * is called back with its own rtnevents, the second one only if the slot
 * still holds the stamp after the first callback.
 */
typedef pollcb_slot_t kqueue_cb_slot_t;

struct kqueue_cb_t {
    kqueue_set_t *set;          /* its lock for the slots too */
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

/* The udata of an add with stamp, and the stamp and fd of an event ev */
#define KQUEUE_CB_UDATA(stamp) ((void *)(apr_uintptr_t)(apr_uint32_t)(stamp))
#define KQUEUE_CB_STAMP(ev) ((apr_uint32_t)(apr_uintptr_t)(ev)->udata)
#define KQUEUE_CB_FD(ev) ((int)(ev)->ident)

/* The slot of the event ev if still the add reported, else NULL */
static APR_INLINE kqueue_cb_slot_t *kqueue_cb_slot(kqueue_cb_t *cb,
                                                   const struct kevent *ev)
{
    kqueue_cb_slot_t *slot = pollcb_slot_find(&cb->slots, KQUEUE_CB_FD(ev));

    if (slot && slot->stamp == KQUEUE_CB_STAMP(ev)) {
        return slot;
    }
    return NULL;
}

/* Delete the filters of the descriptor of the slot of fd and free the slot,
 * which can't be used after this.  The slot tells that the descriptor was
 * in the pollcb, so kqueue_set_remove()'s APR_NOTFOUND is ignored.  Its
 * one-shot filters may be deleted already, once returned, where EV_DISPATCH
 * is missing.
 */
static void kqueue_cb_unregister(kqueue_cb_t *cb, kqueue_cb_slot_t *slot,
                                 int fd)
{
    (void)kqueue_set_remove(cb->set, fd, slot->reqevents);
    pollcb_slot_put(&cb->slots, fd);
}

#if APR_HAS_THREADS
/* Under the lock, mark fd (of pfd) as being called back by this thread */
static void kqueue_cb_calling(kqueue_cb_t *cb, int fd, const apr_pollfd_t *pfd)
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
static void kqueue_cb_called(kqueue_cb_t *cb)
{
    if (cb->drop) {
        kqueue_cb_slot_t *slot = pollcb_slot_find(&cb->slots, cb->calling);

        if (slot && cb->readded) {
            kqueue_cb_unregister(cb, slot, cb->calling);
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
 * adds its socket or file back, for kqueue_cb_called().  Another one opened
 * on the same fd by the callback is not.
 */
static void kqueue_cb_adding(kqueue_cb_t *cb, int fd, const apr_pollfd_t *pfd)
{
    if (fd == cb->calling) {
        cb->readded = (poll_desc_obj(pfd) == cb->calling_obj
                       && apr_os_thread_equal(cb->poller,
                                              apr_os_thread_current()));
    }
}

/* Under the lock, wait for the callback of fd running in another thread,
 * which removes the descriptor again (kqueue_cb_called()).  A callback
 * doesn't wait for itself.  Only the callback running now is waited for,
 * since a later callback of fd is for a descriptor added since.
 */
static void kqueue_cb_wait_called(kqueue_cb_t *cb, int fd)
{
    apr_uint32_t ncalled = cb->ncalled;

    while (cb->calling == fd && cb->ncalled == ncalled
           && !apr_os_thread_equal(cb->poller, apr_os_thread_current())) {
        cb->drop = 1;
        apr_thread_cond_wait(cb->called, cb->set->lock);
    }
}
#else
#define kqueue_cb_calling(cb, fd, pfd) do { } while (0)
#define kqueue_cb_called(cb)          do { } while (0)
#define kqueue_cb_adding(cb, fd, pfd)  do { } while (0)
#define kqueue_cb_wait_called(cb, fd) do { } while (0)
#endif

/* After a callback's error, re-arm the filter of the event ev not called
 * back, if the descriptor is one-shot or edge-triggered and still the add
 * reported.  This report disarmed it or consumed its edge, so it would not
 * be reported again otherwise.  The re-arm reports it again if ready.  Only
 * this filter is re-armed.  The descriptor's other filter, if called back,
 * is the callback's to re-arm.
 */
static void kqueue_cb_rearm(kqueue_cb_t *cb, const struct kevent *ev)
{
    kqueue_cb_slot_t *slot = kqueue_cb_slot(cb, ev);

    if (slot && (slot->reqevents & (APR_POLLONESHOT | APR_POLLET))) {
        /* An error is ignored.  The caller gets the callback's error already. */
        kqueue_set_rearm(cb->set, KQUEUE_CB_FD(ev), ev->filter,
                         slot->reqevents, KQUEUE_CB_UDATA(slot->stamp));
    }
}

static apr_status_t impl_pollcb_cleanup(apr_pollcb_t *pollcb)
{
    kqueue_set_cleanup(pollcb->pollset.kqueue->set);
    return APR_SUCCESS;
}

static apr_status_t impl_pollcb_create(apr_pollcb_t *pollcb,
                                       apr_uint32_t size,
                                       apr_pool_t *p,
                                       apr_uint32_t flags)
{
    kqueue_cb_t *cb;
    apr_status_t rv;

    cb = apr_pcalloc(p, sizeof(*cb));
    /* Always locked: adds and removes may come from any thread */
    rv = kqueue_set_create(&cb->set, size, p,
                           (flags & APR_POLLSET_WAKEABLE) ? pollcb->wakeup_pipe : NULL,
                           &pollcb->wakeup_set, 1);
    if (rv != APR_SUCCESS) {
        return rv;
    }
#if APR_HAS_THREADS
    rv = apr_thread_cond_create(&cb->called, p);
    if (rv != APR_SUCCESS) {
        kqueue_set_cleanup(cb->set);
        return rv;
    }
    cb->calling = -1;
#endif
    apr_pool_cleanup_register(p, &cb->slots, pollcb_slots_cleanup,
                              apr_pool_cleanup_null);

    pollcb->pollset.kqueue = cb;

    return APR_SUCCESS;
}

static apr_status_t impl_pollcb_add(apr_pollcb_t *pollcb,
                                    apr_pollfd_t *descriptor)
{
    kqueue_cb_t *cb = pollcb->pollset.kqueue;
    apr_int16_t reqevents = descriptor->reqevents;
    int fd = poll_desc_fd(descriptor);
    kqueue_cb_slot_t *slot;
    apr_status_t rv;

    if (fd < 0) {
        return APR_EBADF;
    }

    kqueue_set_lock(cb->set);

    if ((rv = pollcb_slot_get(&cb->slots, fd, &slot)) != APR_SUCCESS) {
        kqueue_set_unlock(cb->set);
        return rv;
    }

    rv = kqueue_set_add(cb->set, fd, reqevents,
                        KQUEUE_CB_UDATA(slot->stamp + 1));
    if (rv != APR_SUCCESS) {
        if (!slot->pfd) {
            pollcb_slot_put(&cb->slots, fd); /* frees an unused page */
        }
    }
    else {
        kqueue_cb_adding(cb, fd, descriptor);
        pollcb_slot_set(&cb->slots, fd, descriptor, reqevents);
    }

    kqueue_set_unlock(cb->set);

    return rv;
}

static apr_status_t impl_pollcb_remove(apr_pollcb_t *pollcb,
                                       apr_pollfd_t *descriptor)
{
    kqueue_cb_t *cb = pollcb->pollset.kqueue;
    apr_status_t rv = APR_NOTFOUND;
    /* Read once: the descriptor may change once its callback returns */
    int fd = poll_desc_fd(descriptor);
    kqueue_cb_slot_t *slot;

    if (fd < 0) {
        return APR_NOTFOUND;
    }

    kqueue_set_lock(cb->set);

    slot = pollcb_slot_find(&cb->slots, fd);
    if (slot) {
        kqueue_cb_unregister(cb, slot, fd);
        rv = APR_SUCCESS;
    }
    kqueue_cb_wait_called(cb, fd);

    kqueue_set_unlock(cb->set);

    return rv;
}

static apr_status_t impl_pollcb_poll(apr_pollcb_t *pollcb,
                                     apr_interval_time_t timeout,
                                     apr_pollcb_cb_t func,
                                     void *baton)
{
    kqueue_cb_t *cb = pollcb->pollset.kqueue;
    struct kevent *events = cb->set->events;
    apr_status_t rv;
    int ret, i, woken = 0;

    /* Not from a callback: the batch being called back would be
     * overwritten
     */
    if (cb->in_callbacks) {
        return APR_EINVAL;
    }

    rv = kqueue_set_wait(cb->set, events, cb->set->nevents, timeout, &ret);
    if (rv != APR_SUCCESS) {
        return rv;
    }

    cb->in_callbacks = 1;
    kqueue_set_lock(cb->set);

    for (i = 0; i < ret; i++) {
        kqueue_cb_slot_t *slot = kqueue_cb_slot(cb, &events[i]);
        apr_pollfd_t *pollfd;

        if (!slot) {
            continue; /* removed or added again since */
        }
        pollfd = slot->pfd;
        if (kqueue_set_is_wakeup(cb->set, pollfd)) {
            /* APR_EINTR once the batch is called back.  After a callback's
             * error, the wakeup stays for the next call.
             */
            woken = 1;
            continue;
        }
        pollfd->rtnevents = get_kqueue_revent(events[i].filter,
                                              events[i].flags,
                                              slot->reqevents);
        kqueue_cb_calling(cb, KQUEUE_CB_FD(&events[i]), pollfd);

        kqueue_set_unlock(cb->set);
        rv = func(baton, pollfd);
        kqueue_set_lock(cb->set);

        kqueue_cb_called(cb);
        if (rv != APR_SUCCESS) {
            /* The rest of the batch is for the next call */
            while (++i < ret) {
                kqueue_cb_rearm(cb, &events[i]);
            }
            break;
        }
    }

    kqueue_set_unlock(cb->set);
    cb->in_callbacks = 0;

    if (woken && rv == APR_SUCCESS) {
        kqueue_set_drain_wakeup(cb->set);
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
    "kqueue",
    APR_POLLSET_KQUEUE,
    KQUEUE_OPTIONS
};

const apr_pollcb_provider_t *apr_pollcb_provider_kqueue = &impl_cb;

#endif /* HAVE_KQUEUE */
