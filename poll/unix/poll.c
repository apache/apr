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
#include "apr_atomic.h"
#include "apr_arch_file_io.h"
#include "apr_arch_networkio.h"
#include "apr_arch_misc.h"
#include "apr_arch_poll_private.h"

#define APR_WANT_MEMFUNC
#include "apr_want.h"

#if defined(HAVE_POLL)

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
 * the timeout.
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
        if (timeout > 0) {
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

static apr_int16_t get_event(apr_int16_t event)
{
    apr_int16_t rv = 0;

    if (event & APR_POLLIN)
        rv |= POLLIN;
    if (event & APR_POLLPRI)
        rv |= POLLPRI;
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

    if (event & POLLIN)
        rv |= APR_POLLIN;
    if (event & POLLPRI)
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

struct apr_pollset_private_t
{
    struct pollfd *pollset;
    apr_pollfd_t *query_set;
    apr_pollfd_t *result_set;
#if APR_HAS_THREADS
    /* APR_POLLSET_THREADSAFE: the arrays above are modified under the lock,
     * and apr_pollset_poll() polls a copy of them (taken under the lock)
     * so that descriptors can be added or removed meanwhile; the ready ones
     * are then found again by their descriptor (if still there).
     */
    apr_thread_mutex_t *lock;
    struct pollfd *poll_set;
    apr_pollfd_t *poll_query;
    /* number of threads in poll(), to wake them up on add */
    apr_uint32_t polling;
    /* number of removals, for poll_error() (only compared, wraps) */
    apr_uint32_t nremovals;
#endif
};

#if APR_HAS_THREADS
#define pollset_lock(ps) do { \
    if ((ps)->p->lock) { \
        apr_thread_mutex_lock((ps)->p->lock); \
    } \
} while (0)
#define pollset_unlock(ps) do { \
    if ((ps)->p->lock) { \
        apr_thread_mutex_unlock((ps)->p->lock); \
    } \
} while (0)
#else
#define pollset_lock(ps)    do { } while (0)
#define pollset_unlock(ps)  do { } while (0)
#endif

static apr_status_t impl_pollset_create(apr_pollset_t *pollset,
                                        apr_uint32_t size,
                                        apr_pool_t *p,
                                        apr_uint32_t flags)
{
#if !APR_HAS_THREADS
    if (flags & APR_POLLSET_THREADSAFE) {
        return APR_ENOTIMPL;
    }
#endif

    pollset->p = apr_pcalloc(p, sizeof(apr_pollset_private_t));
    pollset->p->pollset = apr_palloc(p, size * sizeof(struct pollfd));
    pollset->p->query_set = apr_palloc(p, size * sizeof(apr_pollfd_t));
    pollset->p->result_set = apr_palloc(p, size * sizeof(apr_pollfd_t));
#if APR_HAS_THREADS
    if (flags & APR_POLLSET_THREADSAFE) {
        apr_status_t rv = apr_thread_mutex_create(&pollset->p->lock,
                                                  APR_THREAD_MUTEX_DEFAULT,
                                                  p);
        if (rv != APR_SUCCESS) {
            pollset->p = NULL;
            return rv;
        }
        pollset->p->poll_set = apr_palloc(p, size * sizeof(struct pollfd));
        pollset->p->poll_query = apr_palloc(p, size * sizeof(apr_pollfd_t));
    }
#endif

    if (flags & APR_POLLSET_WAKEABLE) {

        apr_status_t rv;

#if WAKEUP_USES_PIPE
        /* Create wakeup pipe */
        if ((rv = apr_poll_create_wakeup_pipe(pollset->pool, &pollset->wakeup_pfd,
                                              pollset->wakeup_pipe))
                != APR_SUCCESS) {
            return rv;
        }
#else
        /* Create wakeup socket */
        if ((rv = apr_poll_create_wakeup_socket(pollset->pool, &pollset->wakeup_pfd,
                                                pollset->wakeup_socket))
            != APR_SUCCESS) {
            return rv;
        }
#endif
        if ((rv = apr_pollset_add(pollset, &pollset->wakeup_pfd)) != APR_SUCCESS) {
            return rv;
        }
    }

    return APR_SUCCESS;
}

/* The index of desc in the pollset (tried at hint first), or -1 */
static apr_int32_t find_desc(apr_pollset_t *pollset,
                             const apr_pollfd_t *desc, apr_uint32_t hint)
{
    apr_uint32_t i;

    if (hint < pollset->nelts
        && pollset->p->query_set[hint].desc.s == desc->desc.s) {
        return hint;
    }
    for (i = 0; i < pollset->nelts; i++) {
        if (pollset->p->query_set[i].desc.s == desc->desc.s) {
            return i;
        }
    }
    return -1;
}

static apr_status_t impl_pollset_add(apr_pollset_t *pollset,
                                     const apr_pollfd_t *descriptor)
{
    apr_os_sock_t fd;
    apr_int32_t k = -1;
    int wakeup = 0;

    if (descriptor->desc_type == APR_POLL_SOCKET) {
        fd = descriptor->desc.s->socketdes;
    }
    else {
#if APR_FILES_AS_SOCKETS
        fd = descriptor->desc.f->filedes;
#else
        return APR_EBADF;
#endif
    }

    pollset_lock(pollset);

    /* An APR_POLLONESHOT descriptor stays in the pollset once returned
     * (disarmed), the next add re-arms it in its slot.
     */
    if (descriptor->reqevents & APR_POLLONESHOT) {
        k = find_desc(pollset, descriptor, 0);
        if (k >= 0
            && !(pollset->p->query_set[k].reqevents & APR_POLLONESHOT)) {
            k = -1;
        }
    }
    if (k < 0) {
        if (pollset->nelts == pollset->nalloc) {
            pollset_unlock(pollset);
            return APR_ENOMEM;
        }
        k = pollset->nelts++;
    }

    pollset->p->query_set[k] = *descriptor;
    pollset->p->pollset[k].fd = fd;
    pollset->p->pollset[k].events = get_event(descriptor->reqevents);

#if APR_HAS_THREADS
    /* A thread polling a copy of the pollset wouldn't see the new descriptor:
     * interrupt it if possible (APR_EINTR, see apr_pollset_add()), else it's
     * polled from the next call.
     */
    wakeup = (pollset->p->polling && (pollset->flags & APR_POLLSET_WAKEABLE)
              && !pollset_is_wakeup(pollset, descriptor));
#endif

    pollset_unlock(pollset);

    if (wakeup) {
        apr_pollset_wakeup(pollset);
    }
    return APR_SUCCESS;
}

static apr_status_t impl_pollset_remove(apr_pollset_t *pollset,
                                        const apr_pollfd_t *descriptor)
{
    apr_uint32_t i;

    pollset_lock(pollset);

    for (i = 0; i < pollset->nelts; i++) {
        if (descriptor->desc.s == pollset->p->query_set[i].desc.s) {
            /* Found an instance of the fd: remove this and any other copies */
            apr_uint32_t dst = i;
#if APR_HAS_THREADS
            pollset->p->nremovals++;
#endif
            apr_uint32_t old_nelts = pollset->nelts;
            pollset->nelts--;
            for (i++; i < old_nelts; i++) {
                if (descriptor->desc.s == pollset->p->query_set[i].desc.s) {
                    pollset->nelts--;
                }
                else {
                    pollset->p->pollset[dst] = pollset->p->pollset[i];
                    pollset->p->query_set[dst] = pollset->p->query_set[i];
                    dst++;
                }
            }
            pollset_unlock(pollset);
            return APR_SUCCESS;
        }
    }

    pollset_unlock(pollset);
    return APR_NOTFOUND;
}

/* Fill in the results (at most max) from the nfds polled fds of query (the
 * pollset's own arrays or a copy of them): the descriptors still in the
 * pollset (and still armed for APR_POLLONESHOT ones, disarmed then); the
 * wakeup pipe drained and *woken set if woken is not NULL (else skipped, not
 * drained). With the pollset locked.
 */
static apr_int32_t get_results(apr_pollset_t *pollset,
                               struct pollfd *fds, apr_pollfd_t *query,
                               apr_uint32_t nfds, int *woken,
                               apr_pollfd_t *results, apr_int32_t max)
{
    apr_uint32_t i;
    apr_int32_t j, k;

    for (i = 0, j = 0; i < nfds && j < max; i++) {
        if (fds[i].revents == 0 || fds[i].fd == DISARMED_FD) {
            continue; /* not ready, or disarmed */
        }
        if (pollset_is_wakeup(pollset, &query[i])) {
            if (woken) {
                pollset_drain_wakeup(pollset);
                *woken = 1;
            }
            continue;
        }
        if (query == pollset->p->query_set) {
            k = i;
        }
        else if ((k = find_desc(pollset, &query[i], i)) < 0) {
            continue; /* removed meanwhile */
        }
        if (pollset->p->query_set[k].reqevents & APR_POLLONESHOT) {
            if (pollset->p->pollset[k].fd == DISARMED_FD) {
                continue; /* returned already (by another thread) */
            }
            pollset->p->pollset[k].fd = DISARMED_FD;
        }
        results[j] = pollset->p->query_set[k];
        results[j].rtnevents = get_revent(fds[i].revents);
        j++;
    }
    return j;
}


/* The error of a failed poll(): APR_EINTR, as apr_pollset_remove() allows,
 * if it's for a socket removed from the APR_POLLSET_THREADSAFE pollset and
 * closed while polled (WSAPoll() fails with WSAENOTSOCK then, or WSAEINVAL
 * when no socket polled is valid anymore), the caller then polls the new
 * set.  With the pollset locked.
 */
static apr_status_t poll_error(apr_pollset_t *pollset, apr_uint32_t nremovals)
{
    apr_status_t rv = apr_get_netos_error();
#if APR_HAS_THREADS
    int closed = APR_STATUS_IS_ENOTSOCK(rv) || APR_STATUS_IS_EBADF(rv);
#ifdef WIN32
    closed = closed || rv == APR_FROM_OS_ERROR(WSAEINVAL);
#endif
    if (closed && pollset->p->nremovals != nremovals) {
        rv = APR_EINTR;
    }
#endif
    return rv;
}

static apr_status_t impl_pollset_poll(apr_pollset_t *pollset,
                                      apr_interval_time_t timeout,
                                      apr_int32_t *num,
                                      const apr_pollfd_t **descriptors)
{
    int ret;
    apr_status_t rv = APR_SUCCESS;
    struct pollfd *fds = pollset->p->pollset;
    apr_pollfd_t *query = pollset->p->query_set;
    apr_uint32_t nfds;
    apr_uint32_t nremovals = 0;

    *num = 0;

    pollset_lock(pollset);
    nfds = pollset->nelts;
#if APR_HAS_THREADS
    if (pollset->p->lock) {
        fds = pollset->p->poll_set;
        query = pollset->p->poll_query;
        memcpy(fds, pollset->p->pollset, nfds * sizeof(*fds));
        memcpy(query, pollset->p->query_set, nfds * sizeof(*query));
        pollset->p->polling++;
        nremovals = pollset->p->nremovals;
    }
#endif
    pollset_unlock(pollset);

    ret = do_poll(fds, nfds, timeout);

    pollset_lock(pollset);
#if APR_HAS_THREADS
    if (pollset->p->lock) {
        pollset->p->polling--;
    }
#endif
    if (ret < 0) {
        rv = poll_error(pollset, nremovals);
    }
    else if (ret == 0) {
        rv = APR_TIMEUP;
    }
    else {
        int woken = 0;

        *num = get_results(pollset, fds, query, nfds, &woken,
                           pollset->p->result_set, nfds);
        if (*num && descriptors) {
            *descriptors = pollset->p->result_set;
        }
        /* EINTR for the wakeup alone, SUCCESS with no descriptor for the
         * events of descriptors removed meanwhile
         */
        rv = (*num || !woken) ? APR_SUCCESS : APR_EINTR;
    }
    pollset_unlock(pollset);

    return rv;
}

/* The index in the pollset of the polled (and armed) fd, -1 if removed or
 * disarmed meanwhile; hint its index when polled, the likely one. With the
 * pollset locked.
 */
static apr_int32_t find_fd(apr_pollset_t *pollset, apr_os_sock_t fd,
                           apr_uint32_t hint)
{
    apr_uint32_t i;

    if (hint < pollset->nelts && pollset->p->pollset[hint].fd == fd) {
        return hint;
    }
    for (i = 0; i < pollset->nelts; i++) {
        if (pollset->p->pollset[i].fd == fd) {
            return i;
        }
    }
    return -1;
}

/* apr_pollset_poller_poll(): poll the poller's copy of the pollfds (taken
 * under the lock), the ready ones found again in the pollset by their fd.
 */
static apr_status_t impl_pollset_poller_create(apr_pollset_poller_t *poller,
                                               apr_pool_t *p)
{
    /* nalloc is fixed */
    poller->buf = apr_palloc(p, poller->pollset->nalloc * sizeof(struct pollfd));
    return APR_SUCCESS;
}

static apr_status_t impl_pollset_poller_poll(apr_pollset_poller_t *poller,
                                             apr_interval_time_t timeout,
                                             apr_int32_t *num)
{
    apr_pollset_t *pollset = poller->pollset;
    struct pollfd *fds = poller->buf;
    apr_uint32_t nfds, i;
    apr_int32_t j, k;
    apr_status_t rv;
    int ret, woken = 0;
    apr_uint32_t nremovals = 0;

    pollset_lock(pollset);
    nfds = pollset->nelts;
    memcpy(fds, pollset->p->pollset, nfds * sizeof(*fds));
#if APR_HAS_THREADS
    pollset->p->polling++;
    nremovals = pollset->p->nremovals;
#endif
    pollset_unlock(pollset);

    ret = do_poll(fds, nfds, timeout);

    pollset_lock(pollset);
#if APR_HAS_THREADS
    pollset->p->polling--;
#endif
    if (ret < 0) {
        rv = poll_error(pollset, nremovals);
        pollset_unlock(pollset);
        return rv;
    }
    if (ret == 0) {
        pollset_unlock(pollset);
        return APR_TIMEUP;
    }
    for (i = 0, j = 0; i < nfds && j < poller->max; i++) {
        if (fds[i].revents == 0 || fds[i].fd == DISARMED_FD) {
            continue; /* not ready, or disarmed */
        }
        if ((k = find_fd(pollset, fds[i].fd, i)) < 0) {
            continue; /* removed or disarmed meanwhile */
        }
        if (pollset_is_wakeup(pollset, &pollset->p->query_set[k])) {
            pollset_drain_wakeup(pollset);
            woken = 1;
            continue;
        }
        if (pollset->p->query_set[k].reqevents & APR_POLLONESHOT) {
            pollset->p->pollset[k].fd = DISARMED_FD;
        }
        poller->results[j] = pollset->p->query_set[k];
        poller->results[j].rtnevents = get_revent(fds[i].revents);
        j++;
    }
    pollset_unlock(pollset);

    *num = j;
    /* EINTR for the wakeup alone, SUCCESS with no descriptor for the events
     * consumed here
     */
    return (j || !woken) ? APR_SUCCESS : APR_EINTR;
}

static apr_status_t impl_pollset_wakeup(apr_pollset_t *pollset)
{
    if (!(pollset->flags & APR_POLLSET_WAKEABLE))
        return APR_EINIT;

    if (apr_atomic_cas32(&pollset->wakeup_set, 1, 0) == 0) {
#if WAKEUP_USES_PIPE
        return apr_file_putc(1, pollset->wakeup_pipe[1]);
#else
        apr_size_t len = 1;
        return apr_socket_send(pollset->wakeup_socket[1], "\1", &len);
#endif
    }

    return APR_SUCCESS;
}

static apr_status_t impl_pollset_cleanup(apr_pollset_t *pollset)
{
    if (pollset->flags & APR_POLLSET_WAKEABLE) {
#if WAKEUP_USES_PIPE
        apr_poll_close_wakeup_pipe(pollset->wakeup_pipe);
#else
        apr_poll_close_wakeup_socket(pollset->wakeup_socket);
#endif
    }

    return APR_SUCCESS;
}

/* The reqevents honored (apr_poll_method_options()) */
#ifdef POLLRDHUP
#define POLL_OPTIONS_RDHUP APR_POLLRDHUP
#else
#define POLL_OPTIONS_RDHUP 0
#endif
#define POLL_OPTIONS (APR_POLLIN | APR_POLLPRI | APR_POLLOUT \
                      | APR_POLLONESHOT | POLL_OPTIONS_RDHUP)

static const apr_pollset_provider_t impl = {
    impl_pollset_create,
    impl_pollset_add,
    impl_pollset_remove,
    impl_pollset_poll,
    impl_pollset_wakeup,
    impl_pollset_poller_create,
    impl_pollset_poller_poll,
    impl_pollset_cleanup,
    "poll",
    APR_POLLSET_POLL,
    POLL_OPTIONS
};

const apr_pollset_provider_t *apr_pollset_provider_poll = &impl;

/* Poll method pollcb.
 * This is probably usable only for WIN32 having WSAPoll
 */
static apr_status_t impl_pollcb_create(apr_pollcb_t *pollcb,
                                       apr_uint32_t size,
                                       apr_pool_t *p,
                                       apr_uint32_t flags)
{
#if APR_HAS_THREADS
    return APR_ENOTIMPL;
#else
    pollcb->fd = -1;

    pollcb->pollset.ps = apr_palloc(p, size * sizeof(struct pollfd));
    pollcb->copyset = apr_palloc(p, size * sizeof(apr_pollfd_t *));

    if (flags & APR_POLLSET_WAKEABLE) {

        apr_status_t rv;

#if WAKEUP_USES_PIPE
        /* Create wakeup pipe */
        if ((rv = apr_poll_create_wakeup_pipe(pollcb->pool, &pollcb->wakeup_pfd,
                                              pollcb->wakeup_pipe))
            != APR_SUCCESS) {
            return rv;
        }
#else
        /* Create wakeup socket */
        if ((rv = apr_poll_create_wakeup_socket(pollcb->pool, &pollcb->wakeup_pfd,
                                                pollcb->wakeup_socket))
            != APR_SUCCESS) {
            return rv;
        }
#endif

        if ((rv = apr_pollcb_add(pollcb, &pollcb->wakeup_pfd)) != APR_SUCCESS) {
            return rv;
        }
    }

    return APR_SUCCESS;
#endif
}

static apr_status_t impl_pollcb_add(apr_pollcb_t *pollcb,
                                    apr_pollfd_t *descriptor)
{
    apr_os_sock_t fd;
    apr_uint32_t i = pollcb->nelts;

    if (descriptor->desc_type == APR_POLL_SOCKET) {
        fd = descriptor->desc.s->socketdes;
    }
    else {
#if APR_FILES_AS_SOCKETS
        fd = descriptor->desc.f->filedes;
#else
        return APR_EBADF;
#endif
    }

    /* An APR_POLLONESHOT descriptor stays in the pollcb once returned
     * (disarmed), the next add re-arms it.
     */
    if (descriptor->reqevents & APR_POLLONESHOT) {
        for (i = 0; i < pollcb->nelts; i++) {
            if (pollcb->copyset[i]->desc.s == descriptor->desc.s
                && (pollcb->copyset[i]->reqevents & APR_POLLONESHOT)) {
                break;
            }
        }
    }
    if (i == pollcb->nelts) {
        if (pollcb->nelts == pollcb->nalloc) {
            return APR_ENOMEM;
        }
        pollcb->nelts++;
    }

    pollcb->pollset.ps[i].fd = fd;
    pollcb->pollset.ps[i].events = get_event(descriptor->reqevents);
    pollcb->copyset[i] = descriptor;

    return APR_SUCCESS;
}

static apr_status_t impl_pollcb_remove(apr_pollcb_t *pollcb,
                                       apr_pollfd_t *descriptor)
{
    apr_uint32_t i;

    for (i = 0; i < pollcb->nelts; i++) {
        if (descriptor->desc.s == pollcb->copyset[i]->desc.s) {
            /* Found an instance of the fd: remove this and any other copies */
            apr_uint32_t dst = i;
            apr_uint32_t old_nelts = pollcb->nelts;
            pollcb->nelts--;
            for (i++; i < old_nelts; i++) {
                if (descriptor->desc.s == pollcb->copyset[i]->desc.s) {
                    pollcb->nelts--;
                }
                else {
                    pollcb->pollset.ps[dst] = pollcb->pollset.ps[i];
                    pollcb->copyset[dst] = pollcb->copyset[i];
                    dst++;
                }
            }
            return APR_SUCCESS;
        }
    }

    return APR_NOTFOUND;
}

static apr_status_t impl_pollcb_poll(apr_pollcb_t *pollcb,
                                     apr_interval_time_t timeout,
                                     apr_pollcb_cb_t func,
                                     void *baton)
{
    int ret;
    apr_status_t rv = APR_SUCCESS;
    apr_uint32_t i;

    ret = do_poll(pollcb->pollset.ps, pollcb->nelts, timeout);
    if (ret < 0) {
        return apr_get_netos_error();
    }
    else if (ret == 0) {
        return APR_TIMEUP;
    }
    else {
        for (i = 0; i < pollcb->nelts; i++) {
            if (pollcb->pollset.ps[i].revents != 0) {
                apr_pollfd_t *pollfd = pollcb->copyset[i];

                if (pollcb_is_wakeup(pollcb, pollfd)) {
                    pollcb_drain_wakeup(pollcb);
                    return APR_EINTR;
                }
                if (pollfd->reqevents & APR_POLLONESHOT) {
                    /* Disarmed until re-added */
                    pollcb->pollset.ps[i].fd = DISARMED_FD;
                }
                pollfd->rtnevents = get_revent(pollcb->pollset.ps[i].revents);
                rv = func(baton, pollfd);
                if (rv) {
                    return rv;
                }
            }
        }
    }
    return rv;
}

static apr_status_t impl_pollcb_wakeup(apr_pollcb_t *pollcb)
{
    if (!(pollcb->flags & APR_POLLSET_WAKEABLE))
        return APR_EINIT;

    if (apr_atomic_cas32(&pollcb->wakeup_set, 1, 0) == 0) {
#if WAKEUP_USES_PIPE
        return apr_file_putc(1, pollcb->wakeup_pipe[1]);
#else
        apr_size_t len = 1;
        return apr_socket_send(pollcb->wakeup_socket[1], "\1", &len);
#endif
    }

    return APR_SUCCESS;
}

static apr_status_t impl_pollcb_cleanup(apr_pollcb_t *pollcb)
{
    if (pollcb->flags & APR_POLLSET_WAKEABLE) {
#if WAKEUP_USES_PIPE
        apr_poll_close_wakeup_pipe(pollcb->wakeup_pipe);
#else
        apr_poll_close_wakeup_socket(pollcb->wakeup_socket);
#endif
    }

    return APR_SUCCESS;
}

static const apr_pollcb_provider_t impl_cb = {
    impl_pollcb_create,
    impl_pollcb_add,
    impl_pollcb_remove,
    impl_pollcb_poll,
    impl_pollcb_wakeup,
    impl_pollcb_cleanup,
    "poll",
    APR_POLLSET_POLL,
    POLL_OPTIONS
};

const apr_pollcb_provider_t *apr_pollcb_provider_poll = &impl_cb;

#endif /* HAVE_POLL */

/* The apr_poll_method_*() getters, for every platform */

#ifdef WIN32
/* What apr_pollset_create_ex() and apr_pollcb_create_ex() resolve
 * APR_POLLSET_DEFAULT to (WSAPoll() favored)
 */
#define POLL_DEFAULT_METHOD APR_POLLSET_POLL
#else
#define POLL_DEFAULT_METHOD POLLSET_DEFAULT_METHOD
#endif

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
    return POLL_DEFAULT_METHOD;
}

APR_DECLARE(const char *) apr_poll_method_name(apr_poll_method_e method)
{
    if (method == APR_POLLSET_DEFAULT) {
        method = POLL_DEFAULT_METHOD;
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
    default:
        return "unknown";
    }
}

APR_DECLARE(apr_int16_t) apr_poll_method_options(apr_poll_method_e method)
{
    const apr_pollset_provider_t *provider;

    if (method == APR_POLLSET_DEFAULT) {
        method = POLL_DEFAULT_METHOD;
    }
    provider = apr_pollset_provider(method);
    return provider ? provider->options : 0;
}
