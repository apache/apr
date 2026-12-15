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
#include "apr_arch_misc.h"
#include "apr_arch_poll_private.h"
#include "apr_thread_cond.h"

#define APR_WANT_MEMFUNC
#include "apr_want.h"

#if defined(HAVE_POLL)

#include "apr_arch_poll_copy.h"

#ifdef HAVE_ALLOCA_H
#include <alloca.h>
#endif

#if defined(HAVE_PPOLL)
#include <time.h>
#endif

#ifdef WIN32
typedef ULONG nfds_t; /* WSAPoll()'s */
#endif

/* A disarmed APR_POLLONESHOT descriptor's fd, ignored by poll() and
 * WSAPoll() (negative), though WSAPoll() sets its revents (POLLNVAL) when
 * other fds are ready: skipped in the results then
 */
#define DISARMED_FD ((apr_os_sock_t)-1)

/* poll() with a timeout in microseconds (negative for no timeout): ppoll() is
 * precise to the microsecond where available, poll() and WSAPoll() take
 * milliseconds (the timeout rounded up then). WSAPoll() requires at least one
 * valid socket: a set empty or with all its descriptors disarmed sleeps for
 * the timeout, forever if negative, as poll() does.  Such a set has no
 * wakeup pipe nor lock, so no other thread may add to it.
 */
static int do_poll(struct pollfd *fds, nfds_t nfds,
                   apr_interval_time_t timeout)
{
#if defined(HAVE_PPOLL)
    struct timespec ts, *tsp = poll_timespec(timeout, &ts);

    return ppoll(fds, nfds, tsp, NULL);
#else
#ifdef WIN32
    nfds_t i;

    for (i = 0; i < nfds && fds[i].fd == DISARMED_FD; i++) {
        continue;
    }
    if (i == nfds) {
        if (timeout < 0) {
            Sleep(INFINITE);
        }
        else if (timeout > 0) {
            apr_sleep(timeout);
        }
        return 0;
    }
#endif
    if (timeout > 0) {
        /* convert microseconds to milliseconds (round up) */
        timeout = (timeout + 999) / 1000;
    }
#ifdef WIN32
    return WSAPoll(fds, nfds, (int)timeout);
#else
    return poll(fds, nfds, (int)timeout);
#endif
#endif
}

/* WinSock's POLLIN is POLLRDNORM | POLLRDBAND, so it includes the
 * out-of-band data, and WSAPoll() rejects POLLPRI.  On Windows, APR_POLLIN
 * asks for POLLRDNORM only and APR_POLLPRI for POLLRDBAND, so out-of-band
 * data wakes up only a socket that asks for it, as poll() does elsewhere.
 */
#ifdef WIN32
#define OS_POLLIN  POLLRDNORM
#define OS_POLLPRI POLLRDBAND
#else
#define OS_POLLIN  POLLIN
#define OS_POLLPRI POLLPRI
#endif

static apr_int16_t get_event(apr_int16_t event)
{
    apr_int16_t rv = 0;

    if (event & APR_POLLIN)
        rv |= OS_POLLIN;
    if (event & APR_POLLPRI)
        rv |= OS_POLLPRI;
    if (event & APR_POLLOUT)
        rv |= POLLOUT;
#ifdef POLLRDHUP
    if (event & APR_POLLRDHUP)
        rv |= POLLRDHUP;
#endif
    /* POLLERR, POLLHUP, and POLLNVAL aren't valid as requested events */

    return rv;
}

static apr_int16_t get_revent(apr_int16_t event)
{
    apr_int16_t rv = 0;

    if (event & OS_POLLIN)
        rv |= APR_POLLIN;
    if (event & OS_POLLPRI)
        rv |= APR_POLLPRI;
    if (event & POLLOUT)
        rv |= APR_POLLOUT;
    if (event & POLLERR)
        rv |= APR_POLLERR;
    if (event & POLLHUP)
        rv |= APR_POLLHUP;
    if (event & POLLNVAL)
        rv |= APR_POLLNVAL;
#ifdef POLLRDHUP
    if (event & POLLRDHUP)
        rv |= APR_POLLRDHUP;
#endif

    return rv;
}

#ifdef POLL_USES_POLL

#define SMALL_POLLSET_LIMIT  8

APR_DECLARE(apr_status_t) apr_poll(apr_pollfd_t *aprset, apr_int32_t num,
                                   apr_int32_t *nsds,
                                   apr_interval_time_t timeout)
{
    int i, num_to_poll;
#ifdef HAVE_C_VARARRAYS
    /* XXX: I trust that this is a segv when insufficient stack exists? */
    struct pollfd pollset[num + 1]; /* +1 since allocating 0 is undefined behaviour */
#elif defined(HAVE_ALLOCA)
    struct pollfd *pollset = alloca(sizeof(struct pollfd) * num);
    if (!pollset)
        return APR_ENOMEM;
#else
    struct pollfd tmp_pollset[SMALL_POLLSET_LIMIT];
    struct pollfd *pollset;

    if (num <= SMALL_POLLSET_LIMIT) {
        pollset = tmp_pollset;
    }
    else {
        /* This does require O(n) to copy the descriptors to the internal
         * mapping.
         */
        pollset = malloc(sizeof(struct pollfd) * num);
        /* The other option is adding an apr_pool_abort() fn to invoke
         * the pool's out of memory handler
         */
        if (!pollset)
            return APR_ENOMEM;
    }
#endif
    for (i = 0; i < num; i++) {
        if (aprset[i].desc_type == APR_POLL_SOCKET) {
            pollset[i].fd = aprset[i].desc.s->socketdes;
        }
        else if (aprset[i].desc_type == APR_POLL_FILE) {
            pollset[i].fd = aprset[i].desc.f->filedes;
        }
        else {
            break;
        }
        pollset[i].events = get_event(aprset[i].reqevents);
    }
    num_to_poll = i;

    i = do_poll(pollset, num_to_poll, timeout);
    (*nsds) = i;

    if (i > 0) { /* poll() sets revents only if an event was signalled;
                  * we don't promise to set rtnevents unless an event
                  * was signalled
                  */
        for (i = 0; i < num; i++) {
            aprset[i].rtnevents = get_revent(pollset[i].revents);
        }
    }

#if !defined(HAVE_C_VARARRAYS) && !defined(HAVE_ALLOCA)
    if (num > SMALL_POLLSET_LIMIT) {
        free(pollset);
    }
#endif

    if ((*nsds) < 0) {
        return apr_get_netos_error();
    }
    if ((*nsds) == 0) {
        return APR_TIMEUP;
    }
    return APR_SUCCESS;
}


#endif /* POLL_USES_POLL */

/* What the poll method's pollset and pollcb share.  It holds the fds given
 * to poll() and the copies of the descriptors, found again by their desc.s.
 * The pollcb's set also holds the caller's descriptors.
 */
struct poll_set_t {
    apr_uint32_t nelts;
    apr_uint32_t nalloc;
    struct pollfd *pollset;
    apr_pollfd_t *query_set;
    apr_pollfd_t **desc_set;        /* the pollcb's, else NULL */
    /* The value of narms when each descriptor was last added or re-armed.
     * Each add increments narms, 64-bit so that it never wraps.  A poll of a
     * copy skips the descriptors added after the copy was taken, and the
     * pollcb calls back only those still holding the stamp they were
     * reported with.  NULL if the set is neither locked nor a pollcb's.
     */
    apr_uint64_t *arm_seq;
    apr_uint64_t narms;
    /* The pollset's or pollcb's wakeup pipe (or socket), NULL if it has
     * none (see poll_has_wakeup())
     */
    const apr_pollfd_t *wakeup_pfd;
#if APR_HAS_THREADS
    /* The lock of a locked set, else NULL: the arrays above are modified
     * under the lock, and poll() polls a copy of them (taken under the lock)
     * so that descriptors can be added or removed meanwhile; the ready ones
     * are then found again by their descriptor (if still there).
     */
    apr_thread_mutex_t *lock;
    struct pollfd *poll_set;
    apr_pollfd_t *poll_query;
    /* number of threads in poll(), to wake them up on add */
    apr_uint32_t polling;
    /* number of removals, for poll_set_closed() (only compared, wraps) */
    apr_uint32_t nremovals;
#endif
};

#if APR_HAS_THREADS
#define poll_set_lock(set) do { \
    if ((set)->lock) { \
        apr_thread_mutex_lock((set)->lock); \
    } \
} while (0)
#define poll_set_unlock(set) do { \
    if ((set)->lock) { \
        apr_thread_mutex_unlock((set)->lock); \
    } \
} while (0)
#else
#define poll_set_lock(set)    do { } while (0)
#define poll_set_unlock(set)  do { } while (0)
#endif

/* Create the set of a pollset or pollcb of size descriptors.  wakeup_pfd is
 * its wakeup pipe, or NULL.  A pollcb's set (descs) keeps the caller's
 * descriptors.  A locked set has a lock and polls a copy of itself.
 */
static apr_status_t poll_set_create(poll_set_t **ret_set, apr_uint32_t size,
                                    apr_pool_t *p,
                                    const apr_pollfd_t *wakeup_pfd,
                                    int descs, int locked)
{
    poll_set_t *set;

    set = apr_pcalloc(p, sizeof(*set));
    set->nalloc = size;
    set->pollset = apr_palloc(p, size * sizeof(struct pollfd));
    set->query_set = apr_palloc(p, size * sizeof(apr_pollfd_t));
    if (descs) {
        set->desc_set = apr_palloc(p, size * sizeof(apr_pollfd_t *));
    }
    if (descs || locked) {
        set->arm_seq = apr_palloc(p, size * sizeof(apr_uint64_t));
    }
    set->wakeup_pfd = wakeup_pfd;
#if APR_HAS_THREADS
    if (locked) {
        apr_status_t rv = apr_thread_mutex_create(&set->lock,
                                                  APR_THREAD_MUTEX_DEFAULT,
                                                  p);
        if (rv != APR_SUCCESS) {
            return rv;
        }
        set->poll_set = apr_palloc(p, size * sizeof(struct pollfd));
        set->poll_query = apr_palloc(p, size * sizeof(apr_pollfd_t));
    }
#endif

    *ret_set = set;
    return APR_SUCCESS;
}

/* Whether the descriptor d is the wakeup pipe (or socket) */
static APR_INLINE int poll_set_is_wakeup(poll_set_t *set,
                                         const apr_pollfd_t *d)
{
    return (set->wakeup_pfd
            && d->desc_type == set->wakeup_pfd->desc_type
            && d->desc.s == set->wakeup_pfd->desc.s);
}

/* The index of desc in the set (tried at hint first), or -1 */
static apr_int32_t poll_set_find(poll_set_t *set, const apr_pollfd_t *desc,
                                 apr_uint32_t hint)
{
    apr_uint32_t i;

    if (hint < set->nelts && set->query_set[hint].desc.s == desc->desc.s) {
        return hint;
    }
    for (i = 0; i < set->nelts; i++) {
        if (set->query_set[i].desc.s == desc->desc.s) {
            return i;
        }
    }
    return -1;
}

/* The fd of a socket, or of a file where files are polled as sockets.
 * Other descriptors fail with APR_EBADF.
 */
static APR_INLINE apr_status_t poll_set_fd(const apr_pollfd_t *descriptor,
                                           apr_os_sock_t *fd)
{
    if (descriptor->desc_type == APR_POLL_SOCKET) {
        *fd = descriptor->desc.s->socketdes;
        return APR_SUCCESS;
    }
#if APR_FILES_AS_SOCKETS
    *fd = descriptor->desc.f->filedes;
    return APR_SUCCESS;
#else
    return APR_EBADF;
#endif
}

/* Add a copy of the descriptor, and desc, the caller's, for a pollcb.  Set
 * *wakeup if a thread polling a copy of the set should be woken up for it.
 * The caller then wakes it up, without the lock.  With the set locked.
 */
static apr_status_t poll_set_add(poll_set_t *set,
                                 const apr_pollfd_t *descriptor,
                                 apr_pollfd_t *desc, int *wakeup)
{
    apr_os_sock_t fd;
    apr_int32_t k = -1;
    apr_status_t rv;

    *wakeup = 0;

    if ((rv = poll_set_fd(descriptor, &fd)) != APR_SUCCESS) {
        return rv;
    }

    /* An APR_POLLONESHOT descriptor stays in the set once returned
     * (disarmed), the next add re-arms it in its slot.
     */
    if (descriptor->reqevents & APR_POLLONESHOT) {
        k = poll_set_find(set, descriptor, 0);
        if (k >= 0 && !(set->query_set[k].reqevents & APR_POLLONESHOT)) {
            k = -1;
        }
    }
    if (k < 0) {
        if (set->nelts == set->nalloc) {
            return APR_ENOMEM;
        }
        k = set->nelts++;
    }

    set->query_set[k] = *descriptor;
    set->pollset[k].fd = fd;
    set->pollset[k].events = get_event(descriptor->reqevents);
    if (set->desc_set) {
        set->desc_set[k] = desc;
    }
    if (set->arm_seq) {
        set->arm_seq[k] = ++set->narms;
    }

#if APR_HAS_THREADS
    /* A thread polling a copy of the set wouldn't see the new descriptor:
     * interrupt it if possible (APR_EINTR, see apr_pollset_add()), else it's
     * polled from the next call.
     */
    *wakeup = (set->polling && set->wakeup_pfd
               && !poll_set_is_wakeup(set, descriptor));
#endif

    return APR_SUCCESS;
}

/* Take every instance of the descriptor s, by its desc.s, out of the set.
 * Return whether it was in the set.  With the set locked.
 */
static int poll_set_compact(poll_set_t *set, const apr_socket_t *s)
{
    const apr_pollfd_t *query_set = set->query_set;
    apr_uint32_t nelts = set->nelts, i, j, dst;

    for (i = 0; i < nelts && query_set[i].desc.s != s; i++) {
        continue;
    }
    if (i == nelts) {
        return 0;
    }

    /* Found an instance of the fd: remove this and any other copies, moving
     * each run of the other descriptors in every array at once.
     */
#if APR_HAS_THREADS
    set->nremovals++;
#endif
    for (dst = i; i < nelts; i = j) {
        apr_uint32_t n;

        for (j = ++i; j < nelts && query_set[j].desc.s != s; j++) {
            continue;
        }
        if ((n = j - i) == 0) {
            continue;
        }
        memmove(&set->pollset[dst], &set->pollset[i],
                n * sizeof(*set->pollset));
        memmove(&set->query_set[dst], &set->query_set[i],
                n * sizeof(*set->query_set));
        if (set->desc_set) {
            memmove(&set->desc_set[dst], &set->desc_set[i],
                    n * sizeof(*set->desc_set));
        }
        if (set->arm_seq) {
            memmove(&set->arm_seq[dst], &set->arm_seq[i],
                    n * sizeof(*set->arm_seq));
        }
        dst += n;
    }
    set->nelts = dst;
    return 1;
}

/* Whether poll() failed with rv for a socket removed from the locked set
 * and closed while polled.  WSAPoll() fails with WSAENOTSOCK then, or with
 * WSAEINVAL when no socket polled is valid anymore.  The caller then polls
 * the new set, without the socket.  With the set locked.
 */
static int poll_set_closed(poll_set_t *set, apr_status_t rv,
                           apr_uint32_t nremovals)
{
#if APR_HAS_THREADS
    int closed = APR_STATUS_IS_ENOTSOCK(rv) || APR_STATUS_IS_EBADF(rv);
#ifdef WIN32
    closed = closed || rv == APR_FROM_OS_ERROR(WSAEINVAL);
#endif
    return closed && set->nremovals != nremovals;
#else
    (void)set;
    (void)rv;
    (void)nremovals;
    return 0;
#endif
}

/* Whether the descriptor at index k was added or re-armed after the copy
 * polled was taken, when the set's narms was narms.  The events polled for
 * its fd may be those of a descriptor removed and closed meanwhile, whose fd
 * it reused, or consumed by another thread before the re-arm.  So it's left
 * armed for the next call.  With the set locked.
 */
static APR_INLINE int poll_set_added_since(poll_set_t *set, apr_uint32_t k,
                                           apr_uint64_t narms)
{
    return set->arm_seq && set->arm_seq[k] > narms;
}

/* The fds polled by poll_set_poll(), and the cursor of poll_set_next() */
typedef struct {
    struct pollfd *fds;
    apr_pollfd_t *query;
    apr_uint64_t narms;             /* the set's when the copy was taken */
    apr_uint32_t nfds;
    apr_uint32_t i;
    apr_int16_t rtnevents;          /* the last poll_set_next()'s */
} poll_set_ready_t;

#define POLL_SET_DONE   (-1)
#define POLL_SET_WAKEUP (-2)

/* Poll the set, or a copy of it taken under the lock if the set is locked.
 * Return APR_SUCCESS if some fds are ready, to be iterated with
 * poll_set_next(), else APR_TIMEUP or the error.  A poll that failed for a
 * socket removed and closed meanwhile is done again with the time left
 * until the deadline.  The set is locked on return, whatever the result.
 */
static apr_status_t poll_set_poll(poll_set_t *set,
                                  apr_interval_time_t timeout,
                                  apr_interval_time_t deadline,
                                  poll_set_ready_t *r)
{
    apr_uint32_t nremovals = 0;
    apr_status_t rv;
    int ret;

    for (;;) {
        poll_set_lock(set);
        r->nfds = set->nelts;
        r->i = 0;
        r->fds = set->pollset;
        r->query = set->query_set;
        r->narms = 0;
#if APR_HAS_THREADS
        if (set->lock) {
            r->fds = set->poll_set;
            r->query = set->poll_query;
            memcpy(r->fds, set->pollset, r->nfds * sizeof(*r->fds));
            memcpy(r->query, set->query_set, r->nfds * sizeof(*r->query));
            r->narms = set->narms;
            set->polling++;
        }
        nremovals = set->nremovals;
#endif
        poll_set_unlock(set);

        ret = do_poll(r->fds, r->nfds, timeout);
        rv = (ret < 0) ? apr_get_netos_error() : APR_SUCCESS;

        poll_set_lock(set);
#if APR_HAS_THREADS
        if (set->lock) {
            set->polling--;
        }
#endif
        if (ret > 0) {
            return APR_SUCCESS;
        }
        r->nfds = 0;
        if (ret == 0) {
            return APR_TIMEUP;
        }
        if (!poll_set_closed(set, rv, nremovals)) {
            return rv;
        }
        poll_set_unlock(set);
        timeout = poll_timeout_left(timeout, deadline);
    }
}

/* Return the index in the set of the next ready descriptor polled by
 * poll_set_poll(), and set r->rtnevents.  It must still be in the set and
 * not added since.  An APR_POLLONESHOT one must still be armed, and is
 * disarmed.  Return POLL_SET_WAKEUP for the wakeup pipe, not drained, and
 * POLL_SET_DONE when none is left.  With the set locked.
 */
static apr_int32_t poll_set_next(poll_set_t *set, poll_set_ready_t *r)
{
    while (r->i < r->nfds) {
        apr_uint32_t i = r->i++;
        apr_int32_t k;

        if (r->fds[i].revents == 0 || r->fds[i].fd == DISARMED_FD) {
            continue; /* not ready, or disarmed */
        }
        if (poll_set_is_wakeup(set, &r->query[i])) {
            return POLL_SET_WAKEUP;
        }
        if (r->query == set->query_set) {
            k = i;
        }
        else if ((k = poll_set_find(set, &r->query[i], i)) < 0
                 || poll_set_added_since(set, k, r->narms)) {
            continue; /* removed, or added again, meanwhile */
        }
        if (set->query_set[k].reqevents & APR_POLLONESHOT) {
            if (set->pollset[k].fd == DISARMED_FD) {
                continue; /* returned already (by another thread) */
            }
            set->pollset[k].fd = DISARMED_FD;
        }
        r->rtnevents = get_revent(r->fds[i].revents);
        return k;
    }
    return POLL_SET_DONE;
}

struct apr_pollset_private_t
{
    poll_set_t *set;
    apr_pollfd_t *result_set;
};

static apr_status_t impl_pollset_create(apr_pollset_t *pollset,
                                        apr_uint32_t size,
                                        apr_pool_t *p,
                                        apr_uint32_t flags)
{
    poll_set_t *set;
    apr_status_t rv;

#if !APR_HAS_THREADS
    if (flags & APR_POLLSET_THREADSAFE) {
        return APR_ENOTIMPL;
    }
#endif

    rv = poll_set_create(&set, size, p,
                         (poll_has_wakeup(APR_POLLSET_POLL, flags, 0)
                          ? &pollset->wakeup_pfd
                          : NULL),
                         0, (flags & APR_POLLSET_THREADSAFE) != 0);
    if (rv != APR_SUCCESS) {
        pollset->p = NULL;
        return rv;
    }
    pollset->p = apr_pcalloc(p, sizeof(apr_pollset_private_t));
    pollset->p->set = set;
    pollset->p->result_set = apr_palloc(p, size * sizeof(apr_pollfd_t));

    return APR_SUCCESS;
}

static apr_status_t impl_pollset_add(apr_pollset_t *pollset,
                                     const apr_pollfd_t *descriptor)
{
    poll_set_t *set = pollset->p->set;
    apr_status_t rv;
    int wakeup;

    poll_set_lock(set);
    rv = poll_set_add(set, descriptor, NULL, &wakeup);
    poll_set_unlock(set);

    if (wakeup) {
        pollset_send_wakeup(pollset);
    }
    return rv;
}

static apr_status_t impl_pollset_remove(apr_pollset_t *pollset,
                                        const apr_pollfd_t *descriptor)
{
    poll_set_t *set = pollset->p->set;
    int found;

    poll_set_lock(set);
    found = poll_set_compact(set, descriptor->desc.s);
    poll_set_unlock(set);

    return found ? APR_SUCCESS : APR_NOTFOUND;
}

static apr_status_t impl_pollset_poll(apr_pollset_t *pollset,
                                      apr_interval_time_t timeout,
                                      apr_int32_t *num,
                                      const apr_pollfd_t **descriptors)
{
    poll_set_t *set = pollset->p->set;
    apr_pollfd_t *results = pollset->p->result_set;
    apr_interval_time_t deadline = poll_deadline(timeout);
    poll_set_ready_t r;
    apr_status_t rv;
    apr_int32_t j, k;
    int woken;

    for (;;) {
        j = 0;
        woken = 0;
        /* Locked on return, whatever the result (see poll_set_poll()) */
        rv = poll_set_poll(set, timeout, deadline, &r);
        if (rv == APR_SUCCESS) {
            while ((k = poll_set_next(set, &r)) != POLL_SET_DONE) {
                if (k == POLL_SET_WAKEUP) {
                    pollset_drain_wakeup(pollset);
                    woken = 1;
                    continue;
                }
                results[j] = set->query_set[k];
                results[j].rtnevents = r.rtnevents;
                j++;
            }
            /* EINTR for the wakeup alone, SUCCESS with no descriptor for the
             * events of descriptors removed meanwhile
             */
            rv = (j || !woken) ? APR_SUCCESS : APR_EINTR;
        }
        poll_set_unlock(set);

        /* Without APR_POLLSET_WAKEABLE, the wakeup alone comes from an add.
         * Poll again, with the added descriptor.
         */
        if (!woken || j || (pollset->flags & APR_POLLSET_WAKEABLE)) {
            break;
        }
        timeout = poll_timeout_left(timeout, deadline);
    }

    *num = j;
    if (j && descriptors) {
        *descriptors = results;
    }
    return rv;
}

/* The index in the set of the polled (and armed) fd, -1 if removed or
 * disarmed meanwhile; hint its index when polled, the likely one. With the
 * set locked.
 */
static apr_int32_t find_fd(poll_set_t *set, apr_os_sock_t fd,
                           apr_uint32_t hint)
{
    apr_uint32_t i;

    if (hint < set->nelts && set->pollset[hint].fd == fd) {
        return hint;
    }
    for (i = 0; i < set->nelts; i++) {
        if (set->pollset[i].fd == fd) {
            return i;
        }
    }
    return -1;
}

/* apr_pollset_poller_poll(): poll the poller's copy of the pollfds (taken
 * under the lock), the ready ones found again in the set by their fd (if
 * not added since).
 */
static apr_status_t impl_pollset_poller_create(apr_pollset_poller_t *poller,
                                               apr_pool_t *p)
{
    /* nalloc is fixed */
    poller->buf = apr_palloc(p, poller->pollset->nalloc * sizeof(struct pollfd));
    return APR_SUCCESS;
}

/* Poll the poller's copy once.  If the wakeup pipe was ready, drain it and
 * set *woken.  A poll that failed for a socket removed and closed meanwhile
 * is done again with the time left until the deadline.
 */
static apr_status_t poller_poll_once(apr_pollset_poller_t *poller,
                                     apr_interval_time_t timeout,
                                     apr_interval_time_t deadline,
                                     apr_int32_t *num, int *woken)
{
    apr_pollset_t *pollset = poller->pollset;
    poll_set_t *set = pollset->p->set;
    struct pollfd *fds = poller->buf;
    apr_uint32_t nfds, i;
    apr_int32_t j, k;
    apr_status_t rv;
    int ret;
    apr_uint32_t nremovals = 0;
    apr_uint64_t narms = 0;
    apr_os_sock_t wakeup_fd = DISARMED_FD;

    *woken = 0;
    if (set->wakeup_pfd) {
        poll_set_fd(set->wakeup_pfd, &wakeup_fd);
    }

    for (;;) {
        poll_set_lock(set);
        nfds = set->nelts;
        memcpy(fds, set->pollset, nfds * sizeof(*fds));
#if APR_HAS_THREADS
        set->polling++;
        nremovals = set->nremovals;
        narms = set->narms;
#endif
        poll_set_unlock(set);

        ret = do_poll(fds, nfds, timeout);
        rv = (ret < 0) ? apr_get_netos_error() : APR_SUCCESS;

        poll_set_lock(set);
#if APR_HAS_THREADS
        set->polling--;
#endif
        if (ret >= 0 || !poll_set_closed(set, rv, nremovals)) {
            break;
        }
        poll_set_unlock(set);
        timeout = poll_timeout_left(timeout, deadline);
    }
    if (ret < 0) {
        poll_set_unlock(set);
        return rv;
    }
    if (ret == 0) {
        poll_set_unlock(set);
        return APR_TIMEUP;
    }
    for (i = 0, j = 0; i < nfds && j < poller->max; i++) {
        if (fds[i].revents == 0 || fds[i].fd == DISARMED_FD) {
            continue; /* not ready, or disarmed */
        }
        if (fds[i].fd == wakeup_fd) {
            /* never removed nor re-armed */
            pollset_drain_wakeup(pollset);
            *woken = 1;
            continue;
        }
        if ((k = find_fd(set, fds[i].fd, i)) < 0
            || poll_set_added_since(set, k, narms)) {
            continue; /* removed or disarmed, or added again, meanwhile */
        }
        if (set->query_set[k].reqevents & APR_POLLONESHOT) {
            set->pollset[k].fd = DISARMED_FD;
        }
        poller->results[j] = set->query_set[k];
        poller->results[j].rtnevents = get_revent(fds[i].revents);
        j++;
    }
    poll_set_unlock(set);

    *num = j;
    /* EINTR for the wakeup alone, SUCCESS with no descriptor for the events
     * consumed here
     */
    return (j || !*woken) ? APR_SUCCESS : APR_EINTR;
}

static apr_status_t impl_pollset_poller_poll(apr_pollset_poller_t *poller,
                                             apr_interval_time_t timeout,
                                             apr_int32_t *num)
{
    apr_interval_time_t deadline = poll_deadline(timeout);
    apr_status_t rv;
    int woken;

    /* Without APR_POLLSET_WAKEABLE, the wakeup alone comes from an add.
     * Poll again, with the added descriptor.
     */
    while ((rv = poller_poll_once(poller, timeout, deadline, num, &woken)) == APR_EINTR
           && woken && !(poller->pollset->flags & APR_POLLSET_WAKEABLE)) {
        timeout = poll_timeout_left(timeout, deadline);
    }
    return rv;
}

/* The reqevents honored (apr_poll_method_options()).  illumos defines
 * POLLRDHUP for its epoll emulation, but its poll() doesn't report it for a
 * socket whose peer shut down its writing side.
 */
#if defined(POLLRDHUP) && !defined(__sun)
#define POLL_OPTIONS_RDHUP APR_POLLRDHUP
#else
#define POLL_OPTIONS_RDHUP 0
#endif
/* macOS' poll() never reports TCP urgent (out-of-band) data: it's built on
 * kqueue's EVFILT_READ, which ignores it.  APR_POLLPRI is not honored there.
 */
#ifdef __APPLE__
#define POLL_OPTIONS_PRI 0
#else
#define POLL_OPTIONS_PRI APR_POLLPRI
#endif
#define POLL_OPTIONS (APR_POLLIN | POLL_OPTIONS_PRI | APR_POLLOUT \
                      | APR_POLLONESHOT | POLL_OPTIONS_RDHUP)

static const apr_pollset_provider_t impl = {
    impl_pollset_create,
    impl_pollset_add,
    impl_pollset_remove,
    impl_pollset_poll,
    NULL,
    impl_pollset_poller_create,
    impl_pollset_poller_poll,
    NULL,
    "poll",
    APR_POLLSET_POLL,
    POLL_OPTIONS
};

const apr_pollset_provider_t *apr_pollset_provider_poll = &impl;

/* The pollcb's set is always locked, so adds and removes may come from any
 * thread, and it polls a copy of its descriptors.  None of this applies
 * without APR_HAS_THREADS.  The ready descriptors are collected first, with
 * the stamp of their add.  They are then called back without the lock, each
 * only if the set still holds that stamp.  So a descriptor removed or added
 * again since it was reported is not called back with that report.  The
 * caller's apr_pollfd_t is never read once removed.
 */
struct poll_cb_t {
    poll_set_t *set;            /* its lock for copy too */
    pollcb_copy_t copy;         /* the batch and the callback's mark */
};

/* After a callback's error, re-arm the APR_POLLONESHOT descriptor of the
 * result res not called back, if the set still holds its add.  This report
 * disarmed it, so it would not be reported again otherwise.  The other
 * descriptors are level-triggered.
 */
static void poll_cb_rearm(poll_cb_t *cb, const pollcb_copy_result_t *res)
{
    poll_set_t *set = cb->set;
    apr_int32_t k = pollcb_copy_find(set->arm_seq, set->nelts, res);

    if (k >= 0 && (set->query_set[k].reqevents & APR_POLLONESHOT)) {
        poll_set_fd(&set->query_set[k], &set->pollset[k].fd);
    }
}

static apr_status_t impl_pollcb_create(apr_pollcb_t *pollcb,
                                       apr_uint32_t size,
                                       apr_pool_t *p,
                                       apr_uint32_t flags)
{
    poll_cb_t *cb;
    apr_status_t rv;

    cb = apr_pcalloc(p, sizeof(*cb));
    /* Always locked: adds and removes may come from any thread */
    rv = poll_set_create(&cb->set, size, p,
                         (poll_has_wakeup(APR_POLLSET_POLL, flags, 1)
                          ? &pollcb->wakeup_pfd
                          : NULL),
                         1, 1);
    if (rv != APR_SUCCESS) {
        return rv;
    }
    rv = pollcb_copy_init(&cb->copy, size, p);
    if (rv != APR_SUCCESS) {
        return rv;
    }
    pollcb->fd = -1;
    pollcb->pollset.poll = cb;

    return APR_SUCCESS;
}

static apr_status_t impl_pollcb_add(apr_pollcb_t *pollcb,
                                    apr_pollfd_t *descriptor)
{
    poll_cb_t *cb = pollcb->pollset.poll;
    apr_status_t rv;
    int wakeup;

    poll_set_lock(cb->set);
    rv = poll_set_add(cb->set, descriptor, descriptor, &wakeup);
    if (rv == APR_SUCCESS) {
        pollcb_copy_adding(&cb->copy, descriptor->desc.s);
    }
    poll_set_unlock(cb->set);

    if (wakeup) {
        pollcb_send_wakeup(pollcb);
    }
    return rv;
}

static apr_status_t impl_pollcb_remove(apr_pollcb_t *pollcb,
                                       apr_pollfd_t *descriptor)
{
    poll_cb_t *cb = pollcb->pollset.poll;
    /* Read once: the descriptor may change once its callback returns */
    const apr_socket_t *s = descriptor->desc.s;
    int found;

    poll_set_lock(cb->set);
    found = poll_set_compact(cb->set, s);
    pollcb_copy_wait_called(&cb->copy, s, cb->set->lock);
    poll_set_unlock(cb->set);

    return found ? APR_SUCCESS : APR_NOTFOUND;
}

static apr_status_t impl_pollcb_poll(apr_pollcb_t *pollcb,
                                     apr_interval_time_t timeout,
                                     apr_pollcb_cb_t func,
                                     void *baton)
{
    poll_cb_t *cb = pollcb->pollset.poll;
    poll_set_t *set = cb->set;
    apr_interval_time_t deadline = poll_deadline(timeout);
    poll_set_ready_t r;
    apr_status_t rv;
    apr_uint32_t i;
    apr_int32_t k;
    int woken;

    /* Not from a callback, which would overwrite the batch being called
     * back.
     */
    if (cb->copy.in_callbacks) {
        return APR_EINVAL;
    }

    for (;;) {
        /* Locked on return, whatever the result (see poll_set_poll()) */
        rv = poll_set_poll(set, timeout, deadline, &r);
        if (rv != APR_SUCCESS) {
            poll_set_unlock(set);
            return rv;
        }

        woken = 0;
        cb->copy.nresults = 0;
        while ((k = poll_set_next(set, &r)) != POLL_SET_DONE) {
            if (k == POLL_SET_WAKEUP) {
                /* Drained once the batch is called back.  After a callback's
                 * error, the wakeup stays for the next call.
                 */
                woken = 1;
                continue;
            }
            pollcb_copy_collect(&cb->copy, set->arm_seq[k], k, r.rtnevents);
        }

        /* Without APR_POLLSET_WAKEABLE, the wakeup alone comes from an add.
         * Poll again, with the added descriptor.
         */
        if (!woken || cb->copy.nresults
            || (pollcb->flags & APR_POLLSET_WAKEABLE)) {
            break;
        }
        poll_set_unlock(set);
        pollcb_drain_wakeup(pollcb);
        timeout = poll_timeout_left(timeout, deadline);
    }

    cb->copy.in_callbacks = 1;

    for (i = 0; i < cb->copy.nresults; i++) {
        const pollcb_copy_result_t *res = &cb->copy.results[i];
        const apr_socket_t *s;
        apr_pollfd_t *pollfd;

        if ((k = pollcb_copy_find(set->arm_seq, set->nelts, res)) < 0) {
            continue; /* removed or added again since */
        }
        pollfd = set->desc_set[k];
        pollfd->rtnevents = res->rtnevents;
        pollcb_copy_calling(&cb->copy, set->query_set[k].desc.s);

        poll_set_unlock(set);
        rv = func(baton, pollfd);
        poll_set_lock(set);

        if ((s = pollcb_copy_called(&cb->copy)) != NULL) {
            poll_set_compact(set, s);
        }
        if (rv != APR_SUCCESS) {
            /* The rest of the batch is for the next call */
            while (++i < cb->copy.nresults) {
                poll_cb_rearm(cb, &cb->copy.results[i]);
            }
            break;
        }
    }

    poll_set_unlock(set);
    cb->copy.in_callbacks = 0;

    /* APR_EINTR for the wakeup with APR_POLLSET_WAKEABLE only.  Otherwise
     * the wakeup pipe is internal.
     */
    if (woken && rv == APR_SUCCESS) {
        pollcb_drain_wakeup(pollcb);
        if (pollcb->flags & APR_POLLSET_WAKEABLE) {
            rv = APR_EINTR;
        }
    }
    return rv;
}

static const apr_pollcb_provider_t impl_cb = {
    impl_pollcb_create,
    impl_pollcb_add,
    impl_pollcb_remove,
    impl_pollcb_poll,
    NULL,
    NULL,
    "poll",
    APR_POLLSET_POLL,
    POLL_OPTIONS
};

const apr_pollcb_provider_t *apr_pollcb_provider_poll = &impl_cb;

#endif /* HAVE_POLL */

/* The apr_poll_method_*() getters, for every platform */

APR_DECLARE(apr_poll_method_e) apr_poll_method_get(void)
{
#ifdef POLL_USES_POLL
    return APR_POLLSET_POLL;
#else
    return APR_POLLSET_SELECT;
#endif
}

APR_DECLARE(apr_poll_method_e) apr_poll_method_default(void)
{
    return POLLSET_DEFAULT_METHOD;
}

APR_DECLARE(const char *) apr_poll_method_name(apr_poll_method_e method)
{
    if (method == APR_POLLSET_DEFAULT) {
        method = POLLSET_DEFAULT_METHOD;
    }
    switch (method) {
    case APR_POLLSET_SELECT:
        return "select";
    case APR_POLLSET_KQUEUE:
        return "kqueue";
    case APR_POLLSET_PORT:
        return "port";
    case APR_POLLSET_EPOLL:
        return "epoll";
    case APR_POLLSET_POLL:
        return "poll";
    case APR_POLLSET_AIO_MSGQ:
        return "asio";
    case APR_POLLSET_AFD:
        return "afd";
    default:
        return "unknown";
    }
}

APR_DECLARE(apr_int16_t) apr_poll_method_options(apr_poll_method_e method)
{
    const apr_pollset_provider_t *provider;

    if (method == APR_POLLSET_DEFAULT) {
        method = POLLSET_DEFAULT_METHOD;
    }
    provider = apr_pollset_provider(method);
    return provider ? provider->options : 0;
}
