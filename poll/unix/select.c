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

#ifdef WIN32
/* POSIX defines 1024 for the FD_SETSIZE */
#define FD_SETSIZE 1024
#endif

#include "apr.h"
#include "apr_poll.h"
#include "apr_time.h"
#include "apr_portable.h"
#include "apr_atomic.h"
#include "apr_arch_file_io.h"
#include "apr_arch_networkio.h"
#include "apr_arch_poll_private.h"

#ifdef POLL_USES_SELECT

APR_DECLARE(apr_status_t) apr_poll(apr_pollfd_t *aprset, int num,
                                   apr_int32_t *nsds,
                                   apr_interval_time_t timeout)
{
    fd_set readset, writeset, exceptset;
    int rv, i;
    int maxfd = -1;
    struct timeval tv, *tvptr;

#ifdef WIN32
    /* On Win32, select() must be presented with at least one socket to
     * poll on, or select() will return WSAEINVAL.  So, we'll just
     * short-circuit and bail now.
     */
    if (num == 0) {
        (*nsds) = 0;
        if (timeout > 0) {
            apr_sleep(timeout);
            return APR_TIMEUP;
        }
        return APR_SUCCESS;
    }
#endif

    if (timeout < 0) {
        tvptr = NULL;
    }
    else {
        tv.tv_sec = (long) apr_time_sec(timeout);
        tv.tv_usec = (long) apr_time_usec(timeout);
        tvptr = &tv;
    }

    FD_ZERO(&readset);
    FD_ZERO(&writeset);
    FD_ZERO(&exceptset);

    for (i = 0; i < num; i++) {
        apr_os_sock_t fd;

        aprset[i].rtnevents = 0;

        if (aprset[i].desc_type == APR_POLL_SOCKET) {
            fd = aprset[i].desc.s->socketdes;
        }
        else if (aprset[i].desc_type == APR_POLL_FILE) {
#if !APR_FILES_AS_SOCKETS
            return APR_EBADF;
#else

            fd = aprset[i].desc.f->filedes;

#endif /* APR_FILES_AS_SOCKETS */
        }
        else {
            break;
        }
#if !defined(WIN32)        /* socket sets handled with array of handles */
        if (fd >= FD_SETSIZE) {
            /* XXX invent new error code so application has a clue */
            return APR_EBADF;
        }
#endif
        if (aprset[i].reqevents & APR_POLLIN) {
            FD_SET(fd, &readset);
        }
        if (aprset[i].reqevents & APR_POLLOUT) {
            FD_SET(fd, &writeset);
        }
        if (aprset[i].reqevents &
            (APR_POLLPRI | APR_POLLERR | APR_POLLHUP | APR_POLLNVAL)) {
            FD_SET(fd, &exceptset);
        }
        if ((int) fd > maxfd) {
            maxfd = (int) fd;
        }
    }

    rv = select(maxfd + 1, &readset, &writeset, &exceptset, tvptr);

    (*nsds) = rv;
    if ((*nsds) == 0) {
        return APR_TIMEUP;
    }
    if ((*nsds) < 0) {
        return apr_get_netos_error();
    }

    (*nsds) = 0;
    for (i = 0; i < num; i++) {
        apr_os_sock_t fd;

        if (aprset[i].desc_type == APR_POLL_SOCKET) {
            fd = aprset[i].desc.s->socketdes;
        }
        else if (aprset[i].desc_type == APR_POLL_FILE) {
#if !APR_FILES_AS_SOCKETS
            return APR_EBADF;
#else
            fd = aprset[i].desc.f->filedes;
#endif
        }
        else {
            break;
        }
        if (FD_ISSET(fd, &readset)) {
            aprset[i].rtnevents |= APR_POLLIN;
        }
        if (FD_ISSET(fd, &writeset)) {
            aprset[i].rtnevents |= APR_POLLOUT;
        }
        if (FD_ISSET(fd, &exceptset)) {
            aprset[i].rtnevents |= APR_POLLERR;
        }
        if (aprset[i].rtnevents) {
            (*nsds)++;
        }
    }

    return APR_SUCCESS;
}

#endif /* POLL_USES_SELECT */

struct apr_pollset_private_t
{
    fd_set readset, writeset, exceptset;
    int maxfd;
    apr_pollfd_t *query_set;
    apr_pollfd_t *result_set;
    /* APR_POLLONESHOT descriptors returned already (out of the sets) */
    char *disarmed;
#if APR_HAS_THREADS
    /* APR_POLLSET_THREADSAFE: the sets and query_set are modified under the
     * lock, and apr_pollset_poll() selects copies of them (taken under the
     * lock) so that descriptors can be added or removed meanwhile; the
     * ready ones are then found again by their descriptor (if still there).
     */
    apr_thread_mutex_t *lock;
    apr_pollfd_t *poll_query;
    /* number of threads in select(), to wake them up on add */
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

static apr_status_t get_desc_fd(const apr_pollfd_t *desc, apr_os_sock_t *fd)
{
    if (desc->desc_type == APR_POLL_SOCKET) {
        *fd = desc->desc.s->socketdes;
    }
    else {
#if !APR_FILES_AS_SOCKETS
        return APR_EBADF;
#else
        *fd = desc->desc.f->filedes;
#endif
    }
    return APR_SUCCESS;
}

static apr_status_t impl_pollset_create(apr_pollset_t *pollset,
                                        apr_uint32_t size,
                                        apr_pool_t *p,
                                        apr_uint32_t flags)
{
#if !APR_HAS_THREADS
    if (flags & APR_POLLSET_THREADSAFE) {
        pollset->p = NULL;
        return APR_ENOTIMPL;
    }
#endif

#ifdef FD_SETSIZE
    if (size > FD_SETSIZE) {
        pollset->p = NULL;
        return APR_EINVAL;
    }
#endif
    pollset->p = apr_pcalloc(p, sizeof(apr_pollset_private_t));
    FD_ZERO(&(pollset->p->readset));
    FD_ZERO(&(pollset->p->writeset));
    FD_ZERO(&(pollset->p->exceptset));
    pollset->p->maxfd = 0;
    pollset->p->query_set = apr_palloc(p, size * sizeof(apr_pollfd_t));
    pollset->p->result_set = apr_palloc(p, size * sizeof(apr_pollfd_t));
    pollset->p->disarmed = apr_pcalloc(p, size);
#if APR_HAS_THREADS
    if (flags & APR_POLLSET_THREADSAFE) {
        apr_status_t rv = apr_thread_mutex_create(&pollset->p->lock,
                                                  APR_THREAD_MUTEX_DEFAULT,
                                                  p);
        if (rv != APR_SUCCESS) {
            pollset->p = NULL;
            return rv;
        }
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
    apr_status_t rv;
    int wakeup = 0;

    if ((rv = get_desc_fd(descriptor, &fd)) != APR_SUCCESS) {
        return rv;
    }
#if !defined(WIN32)         /* socket sets handled with array of handles */
    if (fd >= FD_SETSIZE) {
        /* XXX invent new error code so application has a clue */
        return APR_EBADF;
    }
#endif

    pollset_lock(pollset);

    /* An APR_POLLONESHOT descriptor stays in the pollset once returned
     * (disarmed), the next add re-arms it.
     */
    if (descriptor->reqevents & APR_POLLONESHOT) {
        apr_int32_t k = find_desc(pollset, descriptor, 0);
        if (k >= 0 && (pollset->p->query_set[k].reqevents & APR_POLLONESHOT)) {
            pollset->p->query_set[k] = *descriptor;
            pollset->p->disarmed[k] = 0;
            goto set_fd;
        }
    }

    if (pollset->nelts == pollset->nalloc) {
        pollset_unlock(pollset);
        return APR_ENOMEM;
    }

    pollset->p->query_set[pollset->nelts] = *descriptor;
    pollset->p->disarmed[pollset->nelts] = 0;
    pollset->nelts++;

set_fd:
    /* The events of a descriptor re-armed (still armed or not) are replaced */
    FD_CLR(fd, &(pollset->p->readset));
    FD_CLR(fd, &(pollset->p->writeset));
    FD_CLR(fd, &(pollset->p->exceptset));
    if (descriptor->reqevents & APR_POLLIN) {
        FD_SET(fd, &(pollset->p->readset));
    }
    if (descriptor->reqevents & APR_POLLOUT) {
        FD_SET(fd, &(pollset->p->writeset));
    }
    if (descriptor->reqevents &
        (APR_POLLPRI | APR_POLLERR | APR_POLLHUP | APR_POLLNVAL)) {
        FD_SET(fd, &(pollset->p->exceptset));
    }
    if ((int) fd > pollset->p->maxfd) {
        pollset->p->maxfd = (int) fd;
    }

#if APR_HAS_THREADS
    /* A thread selecting copies of the sets wouldn't see the new descriptor:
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

static apr_status_t impl_pollset_remove(apr_pollset_t * pollset,
                                        const apr_pollfd_t * descriptor)
{
    apr_uint32_t i;
    apr_os_sock_t fd;
    apr_status_t rv;

    if ((rv = get_desc_fd(descriptor, &fd)) != APR_SUCCESS) {
        return rv;
    }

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
                    pollset->p->query_set[dst] = pollset->p->query_set[i];
                    pollset->p->disarmed[dst] = pollset->p->disarmed[i];
                    dst++;
                }
            }
            FD_CLR(fd, &(pollset->p->readset));
            FD_CLR(fd, &(pollset->p->writeset));
            FD_CLR(fd, &(pollset->p->exceptset));
            if (((int) fd == pollset->p->maxfd) && (pollset->p->maxfd > 0)) {
                pollset->p->maxfd--;
            }
            pollset_unlock(pollset);
            return APR_SUCCESS;
        }
    }

    pollset_unlock(pollset);
    return APR_NOTFOUND;
}

static int do_select(int maxfd, fd_set *readset, fd_set *writeset,
                     fd_set *exceptset, apr_interval_time_t timeout)
{
    struct timeval tv, *tvptr;

#ifdef WIN32
    /* On Win32, select() must be presented with at least one socket to
     * poll on, or select() will return WSAEINVAL: none when the pollset is
     * empty or its APR_POLLONESHOT descriptors are all disarmed.
     */
    if (!readset->fd_count && !writeset->fd_count && !exceptset->fd_count) {
        if (timeout > 0) {
            apr_sleep(timeout);
        }
        return 0;
    }
#endif

    if (timeout < 0) {
        tvptr = NULL;
    }
    else {
        tv.tv_sec = (long) apr_time_sec(timeout);
        tv.tv_usec = (long) apr_time_usec(timeout);
        tvptr = &tv;
    }

    return select(maxfd + 1, readset, writeset, exceptset, tvptr);
}

/* Fill in the results (at most max) from the selected sets for the nelts
 * descriptors of query (the pollset's own query_set or a copy of it): the
 * descriptors still in the pollset (and still armed for APR_POLLONESHOT
 * ones, disarmed then); the wakeup pipe drained and *woken set if woken is
 * not NULL (else skipped, not drained). With the pollset locked.
 */
static apr_int32_t get_results(apr_pollset_t *pollset,
                               fd_set *readset, fd_set *writeset,
                               fd_set *exceptset, apr_pollfd_t *query,
                               apr_uint32_t nelts, int *woken,
                               apr_pollfd_t *results, apr_int32_t max)
{
    apr_uint32_t i;
    apr_int32_t j, k;

    for (i = 0, j = 0; i < nelts && j < max; i++) {
        apr_os_sock_t fd;

        /* Look the descriptor up in the pollset before reading its fd: one
         * removed meanwhile (APR_POLLSET_THREADSAFE) may be closed already,
         * its fd -1 (out of range for FD_ISSET()) or reused, or the socket
         * or file freed.  One still in the pollset is still open.
         */
        if (query == pollset->p->query_set) {
            k = i;
        }
        else if ((k = find_desc(pollset, &query[i], i)) < 0) {
            continue; /* removed meanwhile */
        }
        if (get_desc_fd(&pollset->p->query_set[k], &fd) != APR_SUCCESS) {
            continue;
        }
        if (!FD_ISSET(fd, readset) && !FD_ISSET(fd, writeset) &&
            !FD_ISSET(fd, exceptset)) {
            continue;
        }
        if (pollset_is_wakeup(pollset, &pollset->p->query_set[k])) {
            if (woken) {
                pollset_drain_wakeup(pollset);
                *woken = 1;
            }
            continue;
        }
        if (pollset->p->query_set[k].reqevents & APR_POLLONESHOT) {
            if (pollset->p->disarmed[k]) {
                continue; /* returned already (by another thread) */
            }
            pollset->p->disarmed[k] = 1;
            FD_CLR(fd, &(pollset->p->readset));
            FD_CLR(fd, &(pollset->p->writeset));
            FD_CLR(fd, &(pollset->p->exceptset));
        }
        results[j] = pollset->p->query_set[k];
        results[j].rtnevents = 0;
        if (FD_ISSET(fd, readset)) {
            results[j].rtnevents |= APR_POLLIN;
        }
        if (FD_ISSET(fd, writeset)) {
            results[j].rtnevents |= APR_POLLOUT;
        }
        if (FD_ISSET(fd, exceptset)) {
            results[j].rtnevents |= APR_POLLERR;
        }
        j++;
    }
    return j;
}


/* The error of a failed select(): APR_EINTR, as apr_pollset_remove()
 * allows, if it's for a descriptor removed from the APR_POLLSET_THREADSAFE
 * pollset and closed while polled (EBADF, or WSAENOTSOCK on Windows), the
 * caller then polls the new set.  With the pollset locked.
 */
static apr_status_t poll_error(apr_pollset_t *pollset, apr_uint32_t nremovals)
{
    apr_status_t rv = apr_get_netos_error();
#if APR_HAS_THREADS
    if ((APR_STATUS_IS_ENOTSOCK(rv) || APR_STATUS_IS_EBADF(rv))
        && pollset->p->nremovals != nremovals) {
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
    int rs, maxfd;
    fd_set readset, writeset, exceptset;
    apr_pollfd_t *query = pollset->p->query_set;
    apr_uint32_t nelts;
    apr_status_t rv = APR_SUCCESS;
    apr_uint32_t nremovals = 0;

    *num = 0;

    pollset_lock(pollset);
    nelts = pollset->nelts;
    maxfd = pollset->p->maxfd;
    memcpy(&readset, &(pollset->p->readset), sizeof(fd_set));
    memcpy(&writeset, &(pollset->p->writeset), sizeof(fd_set));
    memcpy(&exceptset, &(pollset->p->exceptset), sizeof(fd_set));
#if APR_HAS_THREADS
    if (pollset->p->lock) {
        query = pollset->p->poll_query;
        memcpy(query, pollset->p->query_set, nelts * sizeof(*query));
        pollset->p->polling++;
        nremovals = pollset->p->nremovals;
    }
#endif
    pollset_unlock(pollset);

    rs = do_select(maxfd, &readset, &writeset, &exceptset, timeout);

    pollset_lock(pollset);
#if APR_HAS_THREADS
    if (pollset->p->lock) {
        pollset->p->polling--;
    }
#endif
    if (rs < 0) {
        rv = poll_error(pollset, nremovals);
    }
    else if (rs == 0) {
        rv = APR_TIMEUP;
    }
    else {
        int woken = 0;

        *num = get_results(pollset, &readset, &writeset, &exceptset,
                           query, nelts, &woken, pollset->p->result_set,
                           nelts);
        if (descriptors) {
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

/* apr_pollset_poller_poll(): select copies of the sets (taken under the
 * lock), the ready descriptors found in the pollset's own query set.
 */
static apr_status_t impl_pollset_poller_poll(apr_pollset_poller_t *poller,
                                             apr_interval_time_t timeout,
                                             apr_int32_t *num)
{
    apr_pollset_t *pollset = poller->pollset;
    fd_set readset, writeset, exceptset;
    int rs, maxfd;
    apr_status_t rv;
    apr_uint32_t nremovals = 0;

    pollset_lock(pollset);
    maxfd = pollset->p->maxfd;
    memcpy(&readset, &(pollset->p->readset), sizeof(fd_set));
    memcpy(&writeset, &(pollset->p->writeset), sizeof(fd_set));
    memcpy(&exceptset, &(pollset->p->exceptset), sizeof(fd_set));
#if APR_HAS_THREADS
    pollset->p->polling++;
    nremovals = pollset->p->nremovals;
#endif
    pollset_unlock(pollset);

    rs = do_select(maxfd, &readset, &writeset, &exceptset, timeout);

    pollset_lock(pollset);
#if APR_HAS_THREADS
    pollset->p->polling--;
#endif
    if (rs < 0) {
        rv = poll_error(pollset, nremovals);
    }
    else if (rs == 0) {
        rv = APR_TIMEUP;
    }
    else {
        int woken = 0;

        /* The descriptors still in the pollset (a removed one isn't, one
         * added meanwhile is returned if its fd was polled ready)
         */
        *num = get_results(pollset, &readset, &writeset, &exceptset,
                           pollset->p->query_set, pollset->nelts, &woken,
                           poller->results, poller->max);
        /* EINTR for the wakeup alone, SUCCESS with no descriptor for the
         * events consumed here
         */
        rv = (*num || !woken) ? APR_SUCCESS : APR_EINTR;
    }
    pollset_unlock(pollset);

    return rv;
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
#define SELECT_OPTIONS (APR_POLLIN | APR_POLLPRI | APR_POLLOUT | APR_POLLONESHOT)

static const apr_pollset_provider_t impl = {
    impl_pollset_create,
    impl_pollset_add,
    impl_pollset_remove,
    impl_pollset_poll,
    impl_pollset_wakeup,
    NULL,
    impl_pollset_poller_poll,
    impl_pollset_cleanup,
    "select",
    APR_POLLSET_SELECT,
    SELECT_OPTIONS
};

const apr_pollset_provider_t *apr_pollset_provider_select = &impl;
