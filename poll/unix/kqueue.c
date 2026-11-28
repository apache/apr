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

#ifdef HAVE_KQUEUE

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

/* Queue a delete (EV_RECEIPT), else submit it alone (see
 * add_kqueue_filters())
 */
#ifdef EV_RECEIPT
#define KQUEUE_DEL_NEXT(kq, changes, n) ((n)++)
#else
#define KQUEUE_DEL_NEXT(kq, changes, n) \
    ((void)kevent((kq), &(changes)[(n)], 1, NULL, 0, NULL))
#endif

/* Register the filters of fd for reqevents. Adding a one-shot or edge-triggered
 * descriptor again changes its events as with epoll (EPOLL_CTL_MOD), so:
 * - a filter of an event not requested anymore is deleted, else it would stay
 *   armed with this udata (which its caller may then reuse or free),
 * - EV_ADD on an existing filter only changes its udata and enables it,
 *   keeping the flags it was created with (EV_DISPATCH, EV_CLEAR), so the
 *   filters of an edge-triggered descriptor are deleted first (e.g. it was
 *   one-shot before).
 * A delete fails with ENOENT for a filter not registered, which mustn't stop
 * the adds: with EV_RECEIPT all the changes go in one kevent() call, each
 * reporting its own result (no pending event returned), the deletes' ENOENT
 * ignored; without it a failing change may stop the following ones, so each
 * delete is submitted alone before the adds (KQUEUE_DEL_NEXT()).
 * Returns 0, or -1 with errno set.
 */
static int add_kqueue_filters(int kq, apr_os_sock_t fd, apr_int16_t reqevents,
                              void *udata)
{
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
        return 0;
    }

#ifdef EV_RECEIPT
    if (flags & EV_RECEIPT) {
        struct kevent receipts[4];
        int i, ret = kevent(kq, changes, n, receipts, n, NULL);
        if (ret < 0) {
            return -1;
        }
        /* One receipt per change, in order, its flags being EV_ERROR only */
        for (i = 0; i < ret; i++) {
            if ((receipts[i].flags & EV_ERROR) && receipts[i].data
                && !(i < first_add && receipts[i].data == ENOENT)) {
                errno = (int)receipts[i].data;
                return -1;
            }
        }
        return 0;
    }
#endif
    return kevent(kq, changes, n, NULL, 0, NULL);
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
    int kqueue_fd;
    apr_uint32_t setsize;
    struct kevent *ke_set;
    apr_pollfd_t *result_set;
#if APR_HAS_THREADS
    /* A thread mutex to protect operations on the rings */
    apr_thread_mutex_t *ring_lock;
#endif
    /* A ring containing all of the pollfd_t that are active */
    APR_RING_HEAD(pfd_query_ring_t, pfd_elem_t) query_ring;
    /* A ring of pollfd_t that have been used, and then _remove'd */
    APR_RING_HEAD(pfd_free_ring_t, pfd_elem_t) free_ring;
    /* A ring of pollfd_t where rings that have been _remove'd but
       might still be inside a _poll */
    APR_RING_HEAD(pfd_dead_ring_t, pfd_elem_t) dead_ring;
};

static apr_status_t impl_pollset_cleanup(apr_pollset_t *pollset)
{
    close(pollset->p->kqueue_fd);
    return APR_SUCCESS;
}

static apr_status_t impl_pollset_create(apr_pollset_t *pollset,
                                        apr_uint32_t size,
                                        apr_pool_t *p,
                                        apr_uint32_t flags)
{
    apr_status_t rv;

    pollset->p = apr_pcalloc(p, sizeof(apr_pollset_private_t));

#if APR_HAS_THREADS
    if (flags & APR_POLLSET_THREADSAFE &&
        !(flags & APR_POLLSET_NOCOPY) &&
        ((rv = apr_thread_mutex_create(&pollset->p->ring_lock,
                                       APR_THREAD_MUTEX_DEFAULT,
                                       p)) != APR_SUCCESS)) {
        pollset->p = NULL;
        return rv;
    }
#else
    if (flags & APR_POLLSET_THREADSAFE) {
        pollset->p = NULL;
        return APR_ENOTIMPL;
    }
#endif

    /* POLLIN and POLLOUT are represented in different returned
     * events, so we need 2 entries per descriptor in the result set,
     * both for what is returned by kevent() and what is returned to
     * the caller of apr_pollset_poll() (since it doesn't spend the
     * CPU to coalesce separate APR_POLLIN and APR_POLLOUT events
     * for the same descriptor)
     */
    pollset->p->setsize = 2 * size;
    pollset->p->ke_set = apr_pcalloc(p, pollset->p->setsize * sizeof(struct kevent));

    pollset->p->kqueue_fd = kqueue();
    if (pollset->p->kqueue_fd == -1) {
        pollset->p = NULL;
        return apr_get_netos_error();
    }

    {
        int flags;

        if ((flags = fcntl(pollset->p->kqueue_fd, F_GETFD)) == -1) {
            rv = errno;
            close(pollset->p->kqueue_fd);
            pollset->p = NULL;
            return rv;
        }

        flags |= FD_CLOEXEC;
        if (fcntl(pollset->p->kqueue_fd, F_SETFD, flags) == -1) {
            rv = errno;
            close(pollset->p->kqueue_fd);
            pollset->p = NULL;
            return rv;
        }
    }

    pollset->p->result_set = apr_palloc(p, pollset->p->setsize * sizeof(apr_pollfd_t));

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
    apr_os_sock_t fd;
    apr_status_t rv = APR_SUCCESS;
    pfd_elem_t *elem = NULL;
    int reused = 0;
    void *udata = (void *)descriptor;

    if (!(pollset->flags & APR_POLLSET_NOCOPY)) {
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

        udata = elem;
    }

    if (descriptor->desc_type == APR_POLL_SOCKET) {
        fd = descriptor->desc.s->socketdes;
    }
    else {
        fd = descriptor->desc.f->filedes;
    }

    if (add_kqueue_filters(pollset->p->kqueue_fd, fd, descriptor->reqevents,
                           udata) == -1) {
        rv = apr_get_netos_error();
    }

    if (!(pollset->flags & APR_POLLSET_NOCOPY)) {
        if (rv == APR_SUCCESS || reused) {
            APR_RING_INSERT_TAIL(&(pollset->p->query_ring), elem, pfd_elem_t, link);
        }
        else {
            APR_RING_INSERT_TAIL(&(pollset->p->free_ring), elem, pfd_elem_t, link);
        }

        pollset_unlock_rings();
    }

    return rv;
}

static apr_status_t impl_pollset_remove(apr_pollset_t *pollset,
                                        const apr_pollfd_t *descriptor)
{
    apr_status_t rv;
    apr_os_sock_t fd;
    struct kevent events[2];
    int nevents = 0;

    if (descriptor->desc_type == APR_POLL_SOCKET) {
        fd = descriptor->desc.s->socketdes;
    }
    else {
        fd = descriptor->desc.f->filedes;
    }

    if (descriptor->reqevents & APR_POLLIN) {
        EV_SET(&events[nevents], fd, EVFILT_READ, EV_DELETE, 0, 0, NULL);
        nevents++;
    }
    if (descriptor->reqevents & APR_POLLOUT) {
        EV_SET(&events[nevents], fd, EVFILT_WRITE, EV_DELETE, 0, 0, NULL);
        nevents++;
    }

    rv = APR_NOTFOUND; /* unless at least one of the specified conditions is */
    if (nevents && kevent(pollset->p->kqueue_fd, events, nevents, NULL, 0,
                          NULL) != -1) {
        rv = APR_SUCCESS;
    }

    if (!(pollset->flags & APR_POLLSET_NOCOPY)) {
        pfd_elem_t *ep;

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
    struct timespec tv, *tvptr;
    apr_status_t rv = APR_SUCCESS;

    *num = 0;

    if (timeout < 0) {
        tvptr = NULL;
    }
    else {
        tv.tv_sec = (long) apr_time_sec(timeout);
        tv.tv_nsec = (long) apr_time_usec(timeout) * 1000;
        tvptr = &tv;
    }

    ret = kevent(pollset->p->kqueue_fd, NULL, 0, pollset->p->ke_set,
                 pollset->p->setsize, tvptr);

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
        const apr_pollfd_t *fd;

        for (i = 0, j = 0; i < ret; i++) {
            if (pollset->flags & APR_POLLSET_NOCOPY) {
                fd = (apr_pollfd_t *)pollset->p->ke_set[i].udata;
            }
            else {
                fd = &((pfd_elem_t *)pollset->p->ke_set[i].udata)->pfd;
            }

            if ((pollset->flags & APR_POLLSET_WAKEABLE) &&
                fd->desc_type == APR_POLL_FILE &&
                fd->desc.f == pollset->wakeup_pipe[0]) {
                apr_poll_drain_wakeup_pipe(&pollset->wakeup_set, pollset->wakeup_pipe);
                rv = APR_EINTR;
            }
            else {
                pollset->p->result_set[j] = *fd;
                pollset->p->result_set[j].rtnevents =
                        get_kqueue_revent(pollset->p->ke_set[i].filter,
                                          pollset->p->ke_set[i].flags,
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

        pollset_unlock_rings();
    }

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
    apr_pollset_t *pollset = poller->pollset;
    apr_pollfd_t *results = poller->results;
    struct kevent *events = poller->buf;
    struct timespec tv, *tvptr;
    int ret, i, j, woken = 0;

    *num = 0;

    if (timeout < 0) {
        tvptr = NULL;
    }
    else {
        tv.tv_sec = (long) apr_time_sec(timeout);
        tv.tv_nsec = (long) apr_time_usec(timeout) * 1000;
        tvptr = &tv;
    }

    ret = kevent(pollset->p->kqueue_fd, NULL, 0, events, poller->max, tvptr);
    if (ret < 0) {
        return apr_get_netos_error();
    }
    if (ret == 0) {
        return APR_TIMEUP;
    }

    for (i = 0, j = 0; i < ret; i++) {
        const apr_pollfd_t *fd = (apr_pollfd_t *)events[i].udata;

        if ((pollset->flags & APR_POLLSET_WAKEABLE) &&
            fd->desc_type == APR_POLL_FILE &&
            fd->desc.f == pollset->wakeup_pipe[0]) {
            apr_poll_drain_wakeup_pipe(&pollset->wakeup_set,
                                       pollset->wakeup_pipe);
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
    impl_pollset_poller_create,
    impl_pollset_poller_poll,
    impl_pollset_cleanup,
    "kqueue",
    APR_POLLSET_KQUEUE,
    KQUEUE_OPTIONS
};

const apr_pollset_provider_t *apr_pollset_provider_kqueue = &impl;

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

    fd = kqueue();
    if (fd < 0) {
        return apr_get_netos_error();
    }

    {
        int flags;
        apr_status_t rv;

        if ((flags = fcntl(fd, F_GETFD)) == -1) {
            rv = errno;
            close(fd);
            pollcb->fd = -1;
            return rv;
        }

        flags |= FD_CLOEXEC;
        if (fcntl(fd, F_SETFD, flags) == -1) {
            rv = errno;
            close(fd);
            pollcb->fd = -1;
            return rv;
        }
    }

    pollcb->fd = fd;
    pollcb->pollset.ke = (struct kevent *) apr_pcalloc(p, 2 * size * sizeof(struct kevent));

    return APR_SUCCESS;
}

static apr_status_t impl_pollcb_add(apr_pollcb_t *pollcb,
                                    apr_pollfd_t *descriptor)
{
    apr_os_sock_t fd;
    apr_status_t rv = APR_SUCCESS;

    if (descriptor->desc_type == APR_POLL_SOCKET) {
        fd = descriptor->desc.s->socketdes;
    }
    else {
        fd = descriptor->desc.f->filedes;
    }

    if (add_kqueue_filters(pollcb->fd, fd, descriptor->reqevents,
                           descriptor) == -1) {
        rv = apr_get_netos_error();
    }

    return rv;
}

static apr_status_t impl_pollcb_remove(apr_pollcb_t *pollcb,
                                       apr_pollfd_t *descriptor)
{
    apr_status_t rv;
    apr_os_sock_t fd;
    struct kevent events[2];
    int nevents = 0;

    if (descriptor->desc_type == APR_POLL_SOCKET) {
        fd = descriptor->desc.s->socketdes;
    }
    else {
        fd = descriptor->desc.f->filedes;
    }

    if (descriptor->reqevents & APR_POLLIN) {
        EV_SET(&events[nevents], fd, EVFILT_READ, EV_DELETE, 0, 0, NULL);
        nevents++;
    }
    if (descriptor->reqevents & APR_POLLOUT) {
        EV_SET(&events[nevents], fd, EVFILT_WRITE, EV_DELETE, 0, 0, NULL);
        nevents++;
    }

    rv = APR_NOTFOUND; /* unless at least one of the specified conditions is */
    if (nevents && kevent(pollcb->fd, events, nevents, NULL, 0, NULL) != -1) {
        rv = APR_SUCCESS;
    }

    return rv;
}


static apr_status_t impl_pollcb_poll(apr_pollcb_t *pollcb,
                                     apr_interval_time_t timeout,
                                     apr_pollcb_cb_t func,
                                     void *baton)
{
    int ret, i;
    struct timespec tv, *tvptr;
    apr_status_t rv = APR_SUCCESS;

    if (timeout < 0) {
        tvptr = NULL;
    }
    else {
        tv.tv_sec = (long) apr_time_sec(timeout);
        tv.tv_nsec = (long) apr_time_usec(timeout) * 1000;
        tvptr = &tv;
    }

    ret = kevent(pollcb->fd, NULL, 0, pollcb->pollset.ke, 2 * pollcb->nalloc,
                 tvptr);

    if (ret < 0) {
        rv = apr_get_netos_error();
    }
    else if (ret == 0) {
        rv = APR_TIMEUP;
    }
    else {
        for (i = 0; i < ret; i++) {
            apr_pollfd_t *pollfd = (apr_pollfd_t *)(pollcb->pollset.ke[i].udata);

            if ((pollcb->flags & APR_POLLSET_WAKEABLE) &&
                pollfd->desc_type == APR_POLL_FILE &&
                pollfd->desc.f == pollcb->wakeup_pipe[0]) {
                apr_poll_drain_wakeup_pipe(&pollcb->wakeup_set, pollcb->wakeup_pipe);
                return APR_EINTR;
            }

            pollfd->rtnevents = get_kqueue_revent(pollcb->pollset.ke[i].filter,
                                                  pollcb->pollset.ke[i].flags,
                                                  pollfd->reqevents);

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
    "kqueue",
    APR_POLLSET_KQUEUE,
    KQUEUE_OPTIONS
};

const apr_pollcb_provider_t *apr_pollcb_provider_kqueue = &impl_cb;

#endif /* HAVE_KQUEUE */
