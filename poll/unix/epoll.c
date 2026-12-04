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
#endif

#if defined(HAVE_EPOLL)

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
 * own descriptors beside it, a copying pollset's elements or the caller's
 * apr_pollfd_t in the epoll data.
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

/* Add the descriptor fd requesting reqevents with data, or add it again.
 * Another add changes its events and re-arms a one-shot or edge-triggered
 * descriptor.  These stay registered once added, so try to re-arm them
 * first, in one syscall.  Exclusive ones are deleted when removed and can't
 * be modified, so add them first, and delete and add them again if still
 * registered.
 */
static apr_status_t epoll_set_add(epoll_set_t *set, int fd,
                                  apr_int16_t reqevents, epoll_data_t data)
{
    struct epoll_event ev = { 0 };
    int ret;

    ev.events = get_epoll_event(reqevents);
    ev.data = data;
    if (EPOLL_SET_EXCL(reqevents)) {
        ret = epoll_ctl(set->epoll_fd, EPOLL_CTL_ADD, fd, &ev);
        if (ret != 0 && errno == EEXIST) {
            struct epoll_event del = { 0 };

            epoll_ctl(set->epoll_fd, EPOLL_CTL_DEL, fd, &del);
            ret = epoll_ctl(set->epoll_fd, EPOLL_CTL_ADD, fd, &ev);
        }
    }
    else if (reqevents & (APR_POLLONESHOT | APR_POLLET)) {
        ret = epoll_ctl(set->epoll_fd, EPOLL_CTL_MOD, fd, &ev);
        if (ret != 0 && errno == ENOENT) {
            ret = epoll_ctl(set->epoll_fd, EPOLL_CTL_ADD, fd, &ev);
        }
    }
    else {
        ret = epoll_ctl(set->epoll_fd, EPOLL_CTL_ADD, fd, &ev);
        if (ret != 0 && errno == EEXIST) {
            /* Removed while one-shot or edge-triggered, it's still
             * registered, disarmed.
             */
            ret = epoll_ctl(set->epoll_fd, EPOLL_CTL_MOD, fd, &ev);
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
    struct epoll_event ev = { 0 }; /* ignored by EPOLL_CTL_DEL, but must be
                                    * passed with kernel < 2.6.9
                                    */
    int ret;

    if ((reqevents & (APR_POLLONESHOT | APR_POLLET))
        && !EPOLL_SET_EXCL(reqevents)) {
        ev.events = (reqevents & APR_POLLONESHOT) ? EPOLLONESHOT : EPOLLET;
        ev.data = data;
        ret = epoll_ctl(set->epoll_fd, EPOLL_CTL_MOD, fd, &ev);
    }
    else {
        ret = epoll_ctl(set->epoll_fd, EPOLL_CTL_DEL, fd, &ev);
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
    impl_pollset_poller_create,
    impl_pollset_poller_poll,
    impl_pollset_cleanup,
    "epoll",
    APR_POLLSET_EPOLL,
    EPOLL_OPTIONS
};

const apr_pollset_provider_t *const apr_pollset_provider_epoll = &impl;

static apr_status_t impl_pollcb_cleanup(apr_pollcb_t *pollcb)
{
    epoll_set_cleanup(pollcb->pollset.epoll);
    return APR_SUCCESS;
}

static apr_status_t impl_pollcb_create(apr_pollcb_t *pollcb,
                                       apr_uint32_t size,
                                       apr_pool_t *p,
                                       apr_uint32_t flags)
{
    return epoll_set_create(&pollcb->pollset.epoll, size, p,
                            (flags & APR_POLLSET_WAKEABLE) ? pollcb->wakeup_pipe : NULL,
                            &pollcb->wakeup_set, 0);
}

static apr_status_t impl_pollcb_add(apr_pollcb_t *pollcb,
                                    apr_pollfd_t *descriptor)
{
    epoll_data_t data;

    data.ptr = descriptor;
    return epoll_set_add(pollcb->pollset.epoll, poll_desc_fd(descriptor),
                         descriptor->reqevents, data);
}

static apr_status_t impl_pollcb_remove(apr_pollcb_t *pollcb,
                                       apr_pollfd_t *descriptor)
{
    epoll_data_t data;

    /* A disarmed descriptor is ignored by impl_pollcb_poll() (NULL data) */
    data.ptr = NULL;
    return epoll_set_remove(pollcb->pollset.epoll, poll_desc_fd(descriptor),
                            descriptor->reqevents, data);
}

static apr_status_t impl_pollcb_poll(apr_pollcb_t *pollcb,
                                     apr_interval_time_t timeout,
                                     apr_pollcb_cb_t func,
                                     void *baton)
{
    epoll_set_t *set = pollcb->pollset.epoll;
    apr_status_t rv;
    int ret, i;

    rv = epoll_set_wait(set, set->events, pollcb->nalloc, timeout, &ret);
    if (rv != APR_SUCCESS) {
        return rv;
    }

    for (i = 0; i < ret; i++) {
        apr_pollfd_t *pollfd = (apr_pollfd_t *)(set->events[i].data.ptr);

        if (!pollfd) {
            continue; /* disarmed (ERR/HUP) */
        }
        if (epoll_set_is_wakeup(set, pollfd)) {
            epoll_set_drain_wakeup(set);
            return APR_EINTR;
        }

        pollfd->rtnevents = get_epoll_revent(set->events[i].events);

        rv = func(baton, pollfd);
        if (rv) {
            return rv;
        }
    }

    return rv;
}

static const apr_pollcb_provider_t impl_cb = {
    impl_pollcb_create,
    impl_pollcb_add,
    impl_pollcb_remove,
    impl_pollcb_poll,
    impl_pollcb_cleanup,
    "epoll",
    APR_POLLSET_EPOLL,
    EPOLL_OPTIONS
};

const apr_pollcb_provider_t *const apr_pollcb_provider_epoll = &impl_cb;

#endif /* HAVE_EPOLL */
