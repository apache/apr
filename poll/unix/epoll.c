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

#if defined(HAVE_EPOLL)

#if defined(HAVE_EPOLL_PWAIT2)
#include <time.h>
#endif

/* epoll_wait() with a timeout in microseconds (negative for no timeout):
 * epoll_pwait2() is precise to the microsecond where available (configure),
 * epoll_wait() takes milliseconds (the timeout rounded up then).
 */
static int do_epoll_wait(int epfd, struct epoll_event *events,
                         int maxevents, apr_interval_time_t timeout)
{
#if defined(HAVE_EPOLL_PWAIT2)
    struct timespec ts, *tsp = NULL;

    if (timeout >= 0) {
        ts.tv_sec = (time_t)apr_time_sec(timeout);
        ts.tv_nsec = (long)apr_time_usec(timeout) * 1000;
        tsp = &ts;
    }
    return epoll_pwait2(epfd, events, maxevents, tsp, NULL);
#else
    if (timeout > 0) {
        /* convert microseconds to milliseconds (round up) */
        timeout = (timeout + 999) / 1000;
    }
    return epoll_wait(epfd, events, maxevents, (int)timeout);
#endif
}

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
    if (event & APR_POLLEXCL)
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

struct apr_pollset_private_t
{
    int epoll_fd;
    struct epoll_event *pollset;
    apr_pollfd_t *result_set;
#if APR_HAS_THREADS
    /* A thread mutex to protect operations on the rings */
    apr_thread_mutex_t *ring_lock;
#endif
    /* A ring containing all of the pollfd_t that are active */
    APR_RING_HEAD(pfd_query_ring_t, pfd_elem_t) query_ring;
    /* A ring of pollfd_t that have been used, and then _remove()'d */
    APR_RING_HEAD(pfd_free_ring_t, pfd_elem_t) free_ring;
    /* A ring of pollfd_t where rings that have been _remove()`ed but
        might still be inside a _poll() */
    APR_RING_HEAD(pfd_dead_ring_t, pfd_elem_t) dead_ring;
};

static apr_status_t impl_pollset_cleanup(apr_pollset_t *pollset)
{
    close(pollset->p->epoll_fd);
    return APR_SUCCESS;
}


static apr_status_t impl_pollset_create(apr_pollset_t *pollset,
                                        apr_uint32_t size,
                                        apr_pool_t *p,
                                        apr_uint32_t flags)
{
    apr_status_t rv;
    int fd;

#ifdef HAVE_EPOLL_CREATE1
    fd = epoll_create1(EPOLL_CLOEXEC);
#else
    fd = epoll_create(size);
#endif
    if (fd < 0) {
        pollset->p = NULL;
        return apr_get_netos_error();
    }

#ifndef HAVE_EPOLL_CREATE1
    {
        int fd_flags;

        if ((fd_flags = fcntl(fd, F_GETFD)) == -1) {
            rv = errno;
            close(fd);
            pollset->p = NULL;
            return rv;
        }

        fd_flags |= FD_CLOEXEC;
        if (fcntl(fd, F_SETFD, fd_flags) == -1) {
            rv = errno;
            close(fd);
            pollset->p = NULL;
            return rv;
        }
    }
#endif

    pollset->p = apr_pcalloc(p, sizeof(apr_pollset_private_t));
#if APR_HAS_THREADS
    if ((flags & APR_POLLSET_THREADSAFE) &&
        !(flags & APR_POLLSET_NOCOPY) &&
        ((rv = apr_thread_mutex_create(&pollset->p->ring_lock,
                                       APR_THREAD_MUTEX_DEFAULT,
                                       p)) != APR_SUCCESS)) {
        close(fd);
        pollset->p = NULL;
        return rv;
    }
#else
    if (flags & APR_POLLSET_THREADSAFE) {
        close(fd);
        pollset->p = NULL;
        return APR_ENOTIMPL;
    }
#endif
    pollset->p->epoll_fd = fd;
    pollset->p->pollset = apr_palloc(p, size * sizeof(struct epoll_event));
    pollset->p->result_set = apr_palloc(p, size * sizeof(apr_pollfd_t));

    if (!(flags & APR_POLLSET_NOCOPY)) {
        APR_RING_INIT(&pollset->p->query_ring, pfd_elem_t, link);
        APR_RING_INIT(&pollset->p->free_ring, pfd_elem_t, link);
        APR_RING_INIT(&pollset->p->dead_ring, pfd_elem_t, link);
    }
    return APR_SUCCESS;
}

/* Take the element of a descriptor off the query ring if it's there, for
 * the add to reuse it rather than leak it: a one-shot (disarmed) or
 * edge-triggered descriptor added again is still registered, so its element
 * is still on the ring.
 * Returns NULL otherwise.  Called with the ring lock held.
 */
static pfd_elem_t *take_query_elem(apr_pollset_t *pollset,
                                   const apr_pollfd_t *descriptor)
{
    pfd_elem_t *ep;

    for (ep = APR_RING_FIRST(&(pollset->p->query_ring));
         ep != APR_RING_SENTINEL(&(pollset->p->query_ring), pfd_elem_t, link);
         ep = APR_RING_NEXT(ep, link)) {
        if (ep->pfd.desc.s == descriptor->desc.s) {
            APR_RING_REMOVE(ep, link);
            return ep;
        }
    }
    return NULL;
}

static apr_status_t impl_pollset_add(apr_pollset_t *pollset,
                                     const apr_pollfd_t *descriptor)
{
    struct epoll_event ev = {0};
    int ret;
    pfd_elem_t *elem = NULL;
    int reused = 0;
    apr_status_t rv = APR_SUCCESS;

    ev.events = get_epoll_event(descriptor->reqevents);

    if (pollset->flags & APR_POLLSET_NOCOPY) {
        ev.data.ptr = (void *)descriptor;
    }
    else {
        pollset_lock_rings();

        if (descriptor->reqevents & (APR_POLLONESHOT | APR_POLLET)) {
            elem = take_query_elem(pollset, descriptor);
            reused = (elem != NULL);
        }
        if (!elem && !APR_RING_EMPTY(&(pollset->p->free_ring), pfd_elem_t,
                                     link)) {
            elem = APR_RING_FIRST(&(pollset->p->free_ring));
            APR_RING_REMOVE(elem, link);
        }
        else if (!elem) {
            elem = (pfd_elem_t *) apr_palloc(pollset->pool, sizeof(pfd_elem_t));
            APR_RING_ELEM_INIT(elem, link);
        }
        elem->pfd = *descriptor;
        ev.data.ptr = elem;
    }
    {
        int fd = (descriptor->desc_type == APR_POLL_SOCKET)
                 ? descriptor->desc.s->socketdes
                 : descriptor->desc.f->filedes;
        if (descriptor->reqevents & (APR_POLLONESHOT | APR_POLLET)) {
            /* One-shot and edge-triggered descriptors stay registered once
             * added, NOCOPY pollset or not (disarmed when removed, one-shot
             * ones when returned too), so try to re-arm first (one syscall);
             * adding them again also changes their events.
             */
            ret = epoll_ctl(pollset->p->epoll_fd, EPOLL_CTL_MOD, fd, &ev);
            if (ret != 0 && errno == ENOENT) {
                ret = epoll_ctl(pollset->p->epoll_fd, EPOLL_CTL_ADD, fd, &ev);
            }
        }
        else {
            ret = epoll_ctl(pollset->p->epoll_fd, EPOLL_CTL_ADD, fd, &ev);
            if (ret != 0 && errno == EEXIST) {
                /* Removed while one-shot or edge-triggered, it's still
                 * registered (disarmed)
                 */
                ret = epoll_ctl(pollset->p->epoll_fd, EPOLL_CTL_MOD, fd, &ev);
            }
        }
    }

    if (0 != ret) {
        rv = apr_get_netos_error();
    }

    if (!(pollset->flags & APR_POLLSET_NOCOPY)) {
        if (rv != APR_SUCCESS && !reused) {
            APR_RING_INSERT_TAIL(&(pollset->p->free_ring), elem, pfd_elem_t, link);
        }
        else {
            APR_RING_INSERT_TAIL(&(pollset->p->query_ring), elem, pfd_elem_t, link);
        }
        pollset_unlock_rings();
    }

    return rv;
}

static apr_status_t impl_pollset_remove(apr_pollset_t *pollset,
                                        const apr_pollfd_t *descriptor)
{
    pfd_elem_t *ep;
    apr_status_t rv = APR_SUCCESS;
    struct epoll_event ev = {0}; /* ignored, but must be passed with
                                  * kernel < 2.6.9
                                  */
    int ret;
    int fd = (descriptor->desc_type == APR_POLL_SOCKET)
             ? descriptor->desc.s->socketdes
             : descriptor->desc.f->filedes;

    if (descriptor->reqevents & (APR_POLLONESHOT | APR_POLLET)) {
        /* Disarm but keep it registered, re-armed by the next add (MOD):
         * no events but those always reported (ERR/HUP), at most once
         * (one-shot or edge-triggered) and ignored by impl_pollset_poll()
         * (NULL data). A copying pollset's element still goes to the dead
         * ring below.
         */
        ev.events = (descriptor->reqevents & APR_POLLONESHOT) ? EPOLLONESHOT
                                                              : EPOLLET;
        ev.data.ptr = NULL;
        ret = epoll_ctl(pollset->p->epoll_fd, EPOLL_CTL_MOD, fd, &ev);
    }
    else {
        ret = epoll_ctl(pollset->p->epoll_fd, EPOLL_CTL_DEL, fd, &ev);
    }
    if (ret < 0) {
        rv = APR_NOTFOUND;
    }

    if (!(pollset->flags & APR_POLLSET_NOCOPY)) {
        pollset_lock_rings();

        for (ep = APR_RING_FIRST(&(pollset->p->query_ring));
             ep != APR_RING_SENTINEL(&(pollset->p->query_ring),
                                     pfd_elem_t, link);
             ep = APR_RING_NEXT(ep, link)) {

            if (descriptor->desc.s == ep->pfd.desc.s) {
                APR_RING_REMOVE(ep, link);
                APR_RING_INSERT_TAIL(&(pollset->p->dead_ring),
                                     ep, pfd_elem_t, link);
                break;
            }
        }

        pollset_unlock_rings();
    }

    return rv;
}

static apr_status_t impl_pollset_poll(apr_pollset_t *pollset,
                                           apr_interval_time_t timeout,
                                           apr_int32_t *num,
                                           const apr_pollfd_t **descriptors)
{
    int ret;
    apr_status_t rv = APR_SUCCESS;

    *num = 0;

    ret = do_epoll_wait(pollset->p->epoll_fd, pollset->p->pollset,
                          pollset->nalloc, timeout);

    /* A copying pollset's elements are copied with the ring lock held, so
     * that none is rewritten by an add (re-armed one-shot) nor recycled by
     * another poller (dead ring) meanwhile.
     */
    if (!(pollset->flags & APR_POLLSET_NOCOPY)) {
        pollset_lock_rings();
    }
    if (ret < 0) {
        rv = apr_get_netos_error();
    }
    else if (ret == 0) {
        rv = APR_TIMEUP;
    }
    else {
        int i, j;
        const apr_pollfd_t *fdptr;

        for (i = 0, j = 0; i < ret; i++) {
            void *ptr = pollset->p->pollset[i].data.ptr;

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
            if ((pollset->flags & APR_POLLSET_WAKEABLE) &&
                fdptr->desc_type == APR_POLL_FILE &&
                fdptr->desc.f == pollset->wakeup_pipe[0]) {
                apr_poll_drain_wakeup_pipe(&pollset->wakeup_set, pollset->wakeup_pipe);
                rv = APR_EINTR;
            }
            else {
                pollset->p->result_set[j] = *fdptr;
                pollset->p->result_set[j].rtnevents =
                    get_epoll_revent(pollset->p->pollset[i].events);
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

        pollset_unlock_rings();
    }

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
    apr_pollset_t *pollset = poller->pollset;
    apr_pollfd_t *results = poller->results;
    struct epoll_event *events = poller->buf;
    int ret, i, j, woken = 0;

    *num = 0;

    ret = do_epoll_wait(pollset->p->epoll_fd, events, poller->max, timeout);
    if (ret < 0) {
        return apr_get_netos_error();
    }
    if (ret == 0) {
        return APR_TIMEUP;
    }

    for (i = 0, j = 0; i < ret; i++) {
        const apr_pollfd_t *fdptr = events[i].data.ptr;
        if (!fdptr) {
            continue; /* disarmed (ERR/HUP) */
        }
        if ((pollset->flags & APR_POLLSET_WAKEABLE) &&
            fdptr->desc_type == APR_POLL_FILE &&
            fdptr->desc.f == pollset->wakeup_pipe[0]) {
            apr_poll_drain_wakeup_pipe(&pollset->wakeup_set,
                                       pollset->wakeup_pipe);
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
    close(pollcb->fd);
    return APR_SUCCESS;
}

static apr_status_t impl_pollcb_create(apr_pollcb_t *pollcb,
                                       apr_uint32_t size,
                                       apr_pool_t *p,
                                       apr_uint32_t flags)
{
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
        apr_status_t rv;

        if ((fd_flags = fcntl(fd, F_GETFD)) == -1) {
            rv = errno;
            close(fd);
            pollcb->fd = -1;
            return rv;
        }

        fd_flags |= FD_CLOEXEC;
        if (fcntl(fd, F_SETFD, fd_flags) == -1) {
            rv = errno;
            close(fd);
            pollcb->fd = -1;
            return rv;
        }
    }
#endif

    pollcb->fd = fd;
    pollcb->pollset.epoll = apr_palloc(p, size * sizeof(struct epoll_event));

    return APR_SUCCESS;
}

static apr_status_t impl_pollcb_add(apr_pollcb_t *pollcb,
                                    apr_pollfd_t *descriptor)
{
    struct epoll_event ev = { 0 };
    int ret, fd;

    ev.events = get_epoll_event(descriptor->reqevents);
    ev.data.ptr = (void *) descriptor;

    fd = (descriptor->desc_type == APR_POLL_SOCKET)
         ? descriptor->desc.s->socketdes
         : descriptor->desc.f->filedes;
    if (descriptor->reqevents & (APR_POLLONESHOT | APR_POLLET)) {
        /* One-shot and edge-triggered descriptors stay registered once
         * added (disarmed when removed, one-shot ones when returned too), so
         * try to re-arm first (one syscall); adding them again also changes
         * their events.
         */
        ret = epoll_ctl(pollcb->fd, EPOLL_CTL_MOD, fd, &ev);
        if (ret != 0 && errno == ENOENT) {
            ret = epoll_ctl(pollcb->fd, EPOLL_CTL_ADD, fd, &ev);
        }
    }
    else {
        ret = epoll_ctl(pollcb->fd, EPOLL_CTL_ADD, fd, &ev);
        if (ret != 0 && errno == EEXIST) {
            /* Removed while one-shot or edge-triggered, it's still
             * registered (disarmed)
             */
            ret = epoll_ctl(pollcb->fd, EPOLL_CTL_MOD, fd, &ev);
        }
    }

    if (ret == -1) {
        return apr_get_netos_error();
    }

    return APR_SUCCESS;
}

static apr_status_t impl_pollcb_remove(apr_pollcb_t *pollcb,
                                       apr_pollfd_t *descriptor)
{
    apr_status_t rv = APR_SUCCESS;
    struct epoll_event ev = {0}; /* ignored, but must be passed with
                                  * kernel < 2.6.9
                                  */
    int ret;

    if (descriptor->reqevents & (APR_POLLONESHOT | APR_POLLET)) {
        /* Disarm but keep it registered, re-armed by the next add (MOD):
         * no events but those always reported (ERR/HUP), at most once
         * (one-shot or edge-triggered) and ignored by impl_pollcb_poll()
         * (NULL data).
         */
        int fd = (descriptor->desc_type == APR_POLL_SOCKET)
                 ? descriptor->desc.s->socketdes
                 : descriptor->desc.f->filedes;
        ev.events = (descriptor->reqevents & APR_POLLONESHOT) ? EPOLLONESHOT
                                                              : EPOLLET;
        ev.data.ptr = NULL;
        ret = epoll_ctl(pollcb->fd, EPOLL_CTL_MOD, fd, &ev);
        return (ret < 0) ? APR_NOTFOUND : APR_SUCCESS;
    }

    if (descriptor->desc_type == APR_POLL_SOCKET) {
        ret = epoll_ctl(pollcb->fd, EPOLL_CTL_DEL,
                        descriptor->desc.s->socketdes, &ev);
    }
    else {
        ret = epoll_ctl(pollcb->fd, EPOLL_CTL_DEL,
                        descriptor->desc.f->filedes, &ev);
    }

    if (ret < 0) {
        rv = APR_NOTFOUND;
    }

    return rv;
}


static apr_status_t impl_pollcb_poll(apr_pollcb_t *pollcb,
                                     apr_interval_time_t timeout,
                                     apr_pollcb_cb_t func,
                                     void *baton)
{
    int ret, i;
    apr_status_t rv = APR_SUCCESS;

    ret = do_epoll_wait(pollcb->fd, pollcb->pollset.epoll, pollcb->nalloc,
                          timeout);
    if (ret < 0) {
        rv = apr_get_netos_error();
    }
    else if (ret == 0) {
        rv = APR_TIMEUP;
    }
    else {
        for (i = 0; i < ret; i++) {
            apr_pollfd_t *pollfd = (apr_pollfd_t *)(pollcb->pollset.epoll[i].data.ptr);

            if (!pollfd) {
                continue; /* disarmed (ERR/HUP) */
            }
            if ((pollcb->flags & APR_POLLSET_WAKEABLE) &&
                pollfd->desc_type == APR_POLL_FILE &&
                pollfd->desc.f == pollcb->wakeup_pipe[0]) {
                apr_poll_drain_wakeup_pipe(&pollcb->wakeup_set, pollcb->wakeup_pipe);
                return APR_EINTR;
            }

            pollfd->rtnevents = get_epoll_revent(pollcb->pollset.epoll[i].events);

            rv = func(baton, pollfd);
            if (rv) {
                return rv;
            }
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
