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

#if defined(WIN32) && !defined(FD_SETSIZE)
/* POSIX defines 1024 for the FD_SETSIZE.  A build can define another (e.g.
 * -DFD_SETSIZE=4096), the limit of apr_poll() and of the select method's
 * sets, which take FD_SETSIZE sockets each (apr_poll() puts three on the
 * stack).
 */
#define FD_SETSIZE 1024
#endif

#include "apr.h"
#include "apr_poll.h"
#include "apr_time.h"
#include "apr_portable.h"
#include "apr_arch_file_io.h"
#include "apr_arch_networkio.h"
#include "apr_arch_poll_private.h"
#include "apr_thread_cond.h"
#include "apr_arch_poll_copy.h"

#ifdef WIN32
#ifndef SO_CONNECT_TIME
#define SO_CONNECT_TIME 0x700C /* mswsock.h */
#endif

/* Whether a socket is connected.  SO_CONNECT_TIME is (DWORD)-1 until it is,
 * while getpeername() can't tell since it already succeeds during the
 * connect().  A socket that isn't TCP counts as not connected.
 */
static int select_connected(apr_os_sock_t fd)
{
    DWORD secs = 0;
    int len = sizeof(secs);

    return (getsockopt(fd, SOL_SOCKET, SO_CONNECT_TIME, (char *)&secs, &len) == 0
            && secs != (DWORD)-1);
}
#endif

/* Whether a descriptor asking for reqevents goes in the except set.  The
 * except set reports out-of-band data, so it's needed for APR_POLLPRI only:
 * errors and hangups are reported in the read and write sets.  On Windows it
 * also reports a failed non-blocking connect(), which the write set doesn't,
 * so a socket asking for APR_POLLOUT goes there too.  Whether it's still
 * connecting is checked only when the except set wakes it up (see
 * select_except_revents()): a connected socket is then woken up by
 * out-of-band data only, and no longer selected there unless it asked for
 * APR_POLLPRI.
 */
static APR_INLINE int select_except_wanted(apr_int16_t reqevents)
{
#ifdef WIN32
    return (reqevents & (APR_POLLPRI | APR_POLLOUT)) != 0;
#else
    return (reqevents & APR_POLLPRI) != 0;
#endif
}

/* The events to return for a descriptor found in the except set.  On Windows,
 * a socket asking for APR_POLLOUT that isn't connected has a failed connect(),
 * returned as APR_POLLOUT | APR_POLLERR as poll() reports it elsewhere.
 * Otherwise the descriptor has out-of-band data, returned as APR_POLLPRI if
 * asked for and else ignored.
 */
static apr_int16_t select_except_revents(apr_os_sock_t fd,
                                         apr_int16_t reqevents)
{
#ifdef WIN32
    if ((reqevents & APR_POLLOUT) && !select_connected(fd)) {
        return APR_POLLOUT | APR_POLLERR;
    }
#else
    (void)fd;
#endif
    return reqevents & APR_POLLPRI;
}

static int do_select(int maxfd, fd_set *readset, fd_set *writeset,
                     fd_set *exceptset, apr_interval_time_t timeout)
{
    struct timeval tv, *tvptr;

#ifdef WIN32
    /* On Win32, select() must be presented with at least one socket to
     * poll on, or select() will return WSAEINVAL.  There is none when a
     * pollset is empty or its APR_POLLONESHOT descriptors are all disarmed,
     * or when apr_poll() is given no descriptor, or only ones asking for
     * none of APR_POLLIN, APR_POLLPRI and APR_POLLOUT.  Sleep for the
     * timeout then, forever if negative, as select() does.  Such a pollset
     * has no wakeup pipe nor lock, so no other thread may add to it.
     */
    if (!readset->fd_count && !writeset->fd_count && !exceptset->fd_count) {
        if (timeout < 0) {
            Sleep(INFINITE);
        }
        else if (timeout > 0) {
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

#ifdef POLL_USES_SELECT

APR_DECLARE(apr_status_t) apr_poll(apr_pollfd_t *aprset, int num,
                                   apr_int32_t *nsds,
                                   apr_interval_time_t timeout)
{
    fd_set readset, writeset, exceptset;
    int maxfd, rv, i;
#ifdef WIN32
    apr_interval_time_t deadline = poll_deadline(timeout);
    fd_set ignored; /* sockets no longer selected in the except set */
    int nignored = 0;
#endif

#ifdef WIN32
    /* FD_SET() silently ignores the sockets beyond FD_SETSIZE */
    if (num > FD_SETSIZE) {
        *nsds = 0;
        return APR_EINVAL;
    }

    FD_ZERO(&ignored);

    /* Back here from the end, when ignored out-of-band data alone woke up
     * the select()
     */
again:
#endif
    maxfd = -1;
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
        if (select_except_wanted(aprset[i].reqevents)
#ifdef WIN32
            && (!nignored || !FD_ISSET(fd, &ignored))
#endif
            ) {
            FD_SET(fd, &exceptset);
        }
        if ((int) fd > maxfd) {
            maxfd = (int) fd;
        }
    }

    rv = do_select(maxfd, &readset, &writeset, &exceptset, timeout);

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
            apr_int16_t revents = select_except_revents(fd, aprset[i].reqevents);

#ifdef WIN32
            if (!revents) {
                FD_SET(fd, &ignored);
                nignored++;
            }
#endif
            aprset[i].rtnevents |= revents;
        }
        if (aprset[i].rtnevents) {
            (*nsds)++;
        }
    }

#ifdef WIN32
    /* Select again, for the time left, when the only descriptors ready were
     * sockets woken up by out-of-band data they didn't ask for, then no
     * longer selected in the except set.
     */
    if (!*nsds && nignored) {
        timeout = poll_timeout_left(timeout, deadline);
        goto again;
    }
#endif
    return APR_SUCCESS;
}

#endif /* POLL_USES_SELECT */

/* What the select method's pollset and pollcb share.  It holds the fd_sets
 * given to select() and the copies of the descriptors, found again by their
 * desc.s.  The pollcb's set also holds the caller's descriptors.
 */
struct select_set_t {
    apr_uint32_t nelts;
    apr_uint32_t nalloc;
    fd_set readset, writeset, exceptset;
    int maxfd;
    apr_pollfd_t *query_set;
    apr_pollfd_t **desc_set;        /* the pollcb's, else NULL */
    /* APR_POLLONESHOT descriptors returned already (out of the fd_sets) */
    char *disarmed;
    /* The value of narms when each descriptor was last added or re-armed.
     * Each add increments narms, 64-bit so that it never wraps.  A select of
     * copies skips the descriptors added after the copies were taken, and
     * the pollcb calls back only those still holding the stamp they were
     * reported with.  NULL if the set is neither locked nor a pollcb's.
     */
    apr_uint64_t *arm_seq;
    apr_uint64_t narms;
    /* The pollset's or pollcb's wakeup pipe (or socket), NULL if it has
     * none (see poll_has_wakeup())
     */
    const apr_pollfd_t *wakeup_pfd;
#if APR_HAS_THREADS
    /* The lock of a locked set, else NULL: the fd_sets and query_set are
     * modified under the lock, and select() selects copies of them (taken
     * under the lock) so that descriptors can be added or removed
     * meanwhile; the ready ones are then found again by their descriptor
     * (if still there).
     */
    apr_thread_mutex_t *lock;
    apr_pollfd_t *poll_query;
    /* number of threads in select(), to wake them up on add */
    apr_uint32_t polling;
    /* number of removals, for select_set_closed() (only compared, wraps) */
    apr_uint32_t nremovals;
#endif
};

#if APR_HAS_THREADS
#define select_set_lock(set) do { \
    if ((set)->lock) { \
        apr_thread_mutex_lock((set)->lock); \
    } \
} while (0)
#define select_set_unlock(set) do { \
    if ((set)->lock) { \
        apr_thread_mutex_unlock((set)->lock); \
    } \
} while (0)
#else
#define select_set_lock(set)   do { } while (0)
#define select_set_unlock(set) do { } while (0)
#endif

/* Create the set of a pollset or pollcb of size descriptors.  A size above
 * FD_SETSIZE fails with APR_EINVAL.  wakeup_pfd is its wakeup pipe, or NULL.
 * A pollcb's set (descs) keeps the caller's descriptors.  A locked set has a
 * lock and selects copies of itself.
 */
static apr_status_t select_set_create(select_set_t **ret_set,
                                      apr_uint32_t size, apr_pool_t *p,
                                      const apr_pollfd_t *wakeup_pfd,
                                      int descs, int locked)
{
    select_set_t *set;

#ifdef FD_SETSIZE
    if (size > FD_SETSIZE) {
        return APR_EINVAL;
    }
#endif

    set = apr_pcalloc(p, sizeof(*set));
    set->nalloc = size;
    FD_ZERO(&set->readset);
    FD_ZERO(&set->writeset);
    FD_ZERO(&set->exceptset);
    set->query_set = apr_palloc(p, size * sizeof(apr_pollfd_t));
    set->disarmed = apr_pcalloc(p, size);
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
        set->poll_query = apr_palloc(p, size * sizeof(apr_pollfd_t));
    }
#endif

    *ret_set = set;
    return APR_SUCCESS;
}

/* Whether the descriptor d is the wakeup pipe (or socket) */
static APR_INLINE int select_set_is_wakeup(select_set_t *set,
                                           const apr_pollfd_t *d)
{
    return (set->wakeup_pfd
            && d->desc_type == set->wakeup_pfd->desc_type
            && d->desc.s == set->wakeup_pfd->desc.s);
}

/* The index of desc in the set (tried at hint first), or -1 */
static apr_int32_t select_set_find(select_set_t *set,
                                   const apr_pollfd_t *desc,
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
static APR_INLINE apr_status_t select_set_fd(const apr_pollfd_t *descriptor,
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

/* Select fd for the reqevents (replacing its previous ones) */
static void select_set_arm(select_set_t *set, apr_os_sock_t fd,
                           apr_int16_t reqevents)
{
    FD_CLR(fd, &set->readset);
    FD_CLR(fd, &set->writeset);
    FD_CLR(fd, &set->exceptset);
    if (reqevents & APR_POLLIN) {
        FD_SET(fd, &set->readset);
    }
    if (reqevents & APR_POLLOUT) {
        FD_SET(fd, &set->writeset);
    }
    if (select_except_wanted(reqevents)) {
        FD_SET(fd, &set->exceptset);
    }
    if ((int) fd > set->maxfd) {
        set->maxfd = (int) fd;
    }
}

/* Add a copy of the descriptor, and desc, the caller's, for a pollcb.  Set
 * *wakeup if a thread selecting copies of the set should be woken up for
 * it.  The caller then wakes it up, without the lock.  With the set locked.
 */
static apr_status_t select_set_add(select_set_t *set,
                                   const apr_pollfd_t *descriptor,
                                   apr_pollfd_t *desc, int *wakeup)
{
    apr_os_sock_t fd;
    apr_int32_t k = -1;
    apr_status_t rv;

    *wakeup = 0;

    if ((rv = select_set_fd(descriptor, &fd)) != APR_SUCCESS) {
        return rv;
    }
#if !defined(WIN32)         /* socket sets handled with array of handles */
    if (fd >= FD_SETSIZE) {
        /* XXX invent new error code so application has a clue */
        return APR_EBADF;
    }
#endif

    /* An APR_POLLONESHOT descriptor stays in the set once returned
     * (disarmed), the next add re-arms it in its slot.
     */
    if (descriptor->reqevents & APR_POLLONESHOT) {
        k = select_set_find(set, descriptor, 0);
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
    set->disarmed[k] = 0;
    if (set->desc_set) {
        set->desc_set[k] = desc;
    }
    if (set->arm_seq) {
        set->arm_seq[k] = ++set->narms;
    }
    /* The events of a descriptor re-armed (still armed or not) are replaced */
    select_set_arm(set, fd, descriptor->reqevents);

#if APR_HAS_THREADS
    /* A thread selecting copies of the sets wouldn't see the new descriptor:
     * interrupt it if possible (APR_EINTR, see apr_pollset_add()), else it's
     * polled from the next call.
     */
    *wakeup = (set->polling && set->wakeup_pfd
               && !select_set_is_wakeup(set, descriptor));
#endif

    return APR_SUCCESS;
}

/* Take every instance of the descriptor s, by its desc.s, out of the set.
 * Return whether it was in the set.  With the set locked.
 */
static int select_set_compact(select_set_t *set, const apr_socket_t *s)
{
    const apr_pollfd_t *query_set = set->query_set;
    apr_uint32_t nelts = set->nelts, i, j, dst;
    apr_os_sock_t fd;

    for (i = 0; i < nelts && query_set[i].desc.s != s; i++) {
        continue;
    }
    if (i == nelts) {
        return 0;
    }
    /* Added, so its fd is valid */
    select_set_fd(&query_set[i], &fd);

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
        memmove(&set->query_set[dst], &set->query_set[i],
                n * sizeof(*set->query_set));
        memmove(&set->disarmed[dst], &set->disarmed[i],
                n * sizeof(*set->disarmed));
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

    FD_CLR(fd, &set->readset);
    FD_CLR(fd, &set->writeset);
    FD_CLR(fd, &set->exceptset);
    if (((int) fd == set->maxfd) && (set->maxfd > 0)) {
        set->maxfd--;
    }
    return 1;
}

/* Whether select() failed with rv for a descriptor removed from the locked
 * set and closed while selected.  The error is EBADF, or WSAENOTSOCK on
 * Windows.  The caller then selects the new set, without the descriptor.
 * With the set locked.
 */
static int select_set_closed(select_set_t *set, apr_status_t rv,
                             apr_uint32_t nremovals)
{
#if APR_HAS_THREADS
    return ((APR_STATUS_IS_ENOTSOCK(rv) || APR_STATUS_IS_EBADF(rv))
            && set->nremovals != nremovals);
#else
    (void)set;
    (void)rv;
    (void)nremovals;
    return 0;
#endif
}

/* Whether the descriptor at index k was added or re-armed after the copies
 * selected were taken, when the set's narms was narms.  The events selected
 * for its fd may be those of a descriptor removed and closed meanwhile,
 * whose fd it reused, or consumed by another thread before the re-arm.  So
 * it's left armed for the next call.  With the set locked.
 */
static APR_INLINE int select_set_added_since(select_set_t *set,
                                             apr_uint32_t k,
                                             apr_uint64_t narms)
{
    return set->arm_seq && set->arm_seq[k] > narms;
}

/* The fd_sets selected by select_set_poll(), and the cursor of
 * select_set_next()
 */
typedef struct {
    fd_set readset, writeset, exceptset;
    apr_pollfd_t *query;            /* the set's query_set or a copy */
    apr_uint64_t narms;             /* the set's when the copies were taken */
    apr_uint32_t nelts;
    apr_uint32_t i;
    apr_int16_t rtnevents;          /* the last select_set_next()'s */
    apr_uint32_t nignored;          /* sockets woken up by ignored urgent data */
} select_set_ready_t;

#define SELECT_SET_DONE   (-1)
#define SELECT_SET_WAKEUP (-2)

/* Select copies of the fd_sets, taken under the lock if the set is locked.
 * Return APR_SUCCESS if some fds are ready, to be iterated with
 * select_set_next(), else APR_TIMEUP or the error.  The descriptors are a
 * copy taken with the fd_sets if copy and the set is locked, else the set's
 * own at select()'s return.  A select() that failed for a descriptor removed
 * and closed meanwhile is done again with the time left until the deadline.
 * The set is locked on return, whatever the result.
 */
static apr_status_t select_set_poll(select_set_t *set,
                                    apr_interval_time_t timeout,
                                    apr_interval_time_t deadline, int copy,
                                    select_set_ready_t *r)
{
    apr_uint32_t nremovals = 0;
    apr_status_t rv;
    int rs, maxfd;

    for (;;) {
        select_set_lock(set);
        maxfd = set->maxfd;
        memcpy(&r->readset, &set->readset, sizeof(fd_set));
        memcpy(&r->writeset, &set->writeset, sizeof(fd_set));
        memcpy(&r->exceptset, &set->exceptset, sizeof(fd_set));
        r->query = set->query_set;
        r->nelts = set->nelts;
        r->narms = set->narms;
        r->i = 0;
        r->nignored = 0;
#if APR_HAS_THREADS
        if (set->lock && copy) {
            r->query = set->poll_query;
            memcpy(r->query, set->query_set, r->nelts * sizeof(*r->query));
        }
        nremovals = set->nremovals;
        set->polling++;
#endif
        select_set_unlock(set);

        rs = do_select(maxfd, &r->readset, &r->writeset, &r->exceptset, timeout);
        rv = (rs < 0) ? apr_get_netos_error() : APR_SUCCESS;

        select_set_lock(set);
#if APR_HAS_THREADS
        set->polling--;
#endif
        if (rs > 0) {
            break;
        }
        r->nelts = 0;
        if (rs == 0) {
            return APR_TIMEUP;
        }
        if (!select_set_closed(set, rv, nremovals)) {
            return rv;
        }
        select_set_unlock(set);
        timeout = poll_timeout_left(timeout, deadline);
    }
    if (r->query == set->query_set) {
        r->nelts = set->nelts;
    }
    return APR_SUCCESS;
}

/* Return the index in the set of the next ready descriptor selected by
 * select_set_poll(), and set r->rtnevents.  It must still be in the set
 * and not added since.  An APR_POLLONESHOT one must still be armed, and is
 * disarmed.  Return SELECT_SET_WAKEUP for the wakeup pipe, not drained, and
 * SELECT_SET_DONE when none is left.  With the set locked.
 */
static apr_int32_t select_set_next(select_set_t *set, select_set_ready_t *r)
{
    while (r->i < r->nelts) {
        apr_uint32_t i = r->i++;
        apr_os_sock_t fd;
        apr_int32_t k;

        /* Look the descriptor up in the set before reading its fd: one
         * removed meanwhile (locked set) may be closed already, its fd -1
         * (out of range for FD_ISSET()) or reused, or the socket or file
         * freed.  One still in the set is still open.
         */
        if (r->query == set->query_set) {
            k = i;
        }
        else if ((k = select_set_find(set, &r->query[i], i)) < 0) {
            continue; /* removed meanwhile */
        }
        if (select_set_added_since(set, k, r->narms)) {
            continue; /* added again meanwhile */
        }
        if (select_set_fd(&set->query_set[k], &fd) != APR_SUCCESS) {
            continue;
        }
        if (!FD_ISSET(fd, &r->readset) && !FD_ISSET(fd, &r->writeset)
            && !FD_ISSET(fd, &r->exceptset)) {
            continue;
        }
        if (select_set_is_wakeup(set, &set->query_set[k])) {
            return SELECT_SET_WAKEUP;
        }
        r->rtnevents = 0;
        if (FD_ISSET(fd, &r->readset)) {
            r->rtnevents |= APR_POLLIN;
        }
        if (FD_ISSET(fd, &r->writeset)) {
            r->rtnevents |= APR_POLLOUT;
        }
        if (FD_ISSET(fd, &r->exceptset)) {
            apr_int16_t revents = select_except_revents(fd, set->query_set[k].reqevents);

            if (!revents) {
                /* The socket has out-of-band data it didn't ask for.  It was
                 * put in the except set for its connect() (Windows) and has
                 * connected since, so take it out: otherwise select() would
                 * keep returning at once until the data is read.
                 */
                FD_CLR(fd, &set->exceptset);
                r->nignored++;
            }
            r->rtnevents |= revents;
        }
        if (!r->rtnevents) {
            continue;
        }
        if (set->query_set[k].reqevents & APR_POLLONESHOT) {
            if (set->disarmed[k]) {
                continue; /* returned already (by another thread) */
            }
            set->disarmed[k] = 1;
            FD_CLR(fd, &set->readset);
            FD_CLR(fd, &set->writeset);
            FD_CLR(fd, &set->exceptset);
        }
        return k;
    }
    return SELECT_SET_DONE;
}

struct apr_pollset_private_t
{
    select_set_t *set;
    apr_pollfd_t *result_set;
};

static apr_status_t impl_pollset_create(apr_pollset_t *pollset,
                                        apr_uint32_t size,
                                        apr_pool_t *p,
                                        apr_uint32_t flags)
{
    select_set_t *set;
    apr_status_t rv;

#if !APR_HAS_THREADS
    if (flags & APR_POLLSET_THREADSAFE) {
        pollset->p = NULL;
        return APR_ENOTIMPL;
    }
#endif

    rv = select_set_create(&set, size, p,
                           (poll_has_wakeup(APR_POLLSET_SELECT, flags, 0)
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
    select_set_t *set = pollset->p->set;
    apr_status_t rv;
    int wakeup;

    select_set_lock(set);
    rv = select_set_add(set, descriptor, NULL, &wakeup);
    select_set_unlock(set);

    if (wakeup) {
        pollset_send_wakeup(pollset);
    }
    return rv;
}

static apr_status_t impl_pollset_remove(apr_pollset_t *pollset,
                                        const apr_pollfd_t *descriptor)
{
    select_set_t *set = pollset->p->set;
    apr_os_sock_t fd;
    apr_status_t rv;
    int found;

    if ((rv = select_set_fd(descriptor, &fd)) != APR_SUCCESS) {
        return rv;
    }

    select_set_lock(set);
    found = select_set_compact(set, descriptor->desc.s);
    select_set_unlock(set);

    return found ? APR_SUCCESS : APR_NOTFOUND;
}

static apr_status_t impl_pollset_poll(apr_pollset_t *pollset,
                                      apr_interval_time_t timeout,
                                      apr_int32_t *num,
                                      const apr_pollfd_t **descriptors)
{
    select_set_t *set = pollset->p->set;
    apr_pollfd_t *results = pollset->p->result_set;
    apr_interval_time_t deadline = poll_deadline(timeout);
    select_set_ready_t r;
    apr_status_t rv;
    apr_int32_t j, k;
    int woken;

    for (;;) {
        j = 0;
        woken = 0;
        /* Locked on return, whatever the result (see select_set_poll()) */
        rv = select_set_poll(set, timeout, deadline, 1, &r);
        if (rv == APR_SUCCESS) {
            while ((k = select_set_next(set, &r)) != SELECT_SET_DONE) {
                if (k == SELECT_SET_WAKEUP) {
                    pollset_drain_wakeup(pollset);
                    woken = 1;
                    continue;
                }
                results[j] = set->query_set[k];
                results[j].rtnevents = r.rtnevents;
                j++;
            }
            if (descriptors) {
                *descriptors = results;
            }
            /* EINTR for the wakeup alone, SUCCESS with no descriptor for the
             * events of descriptors removed meanwhile
             */
            rv = (j || !woken) ? APR_SUCCESS : APR_EINTR;
        }
        select_set_unlock(set);

        /* Ignored urgent data alone woke the poll up (Windows): poll again
         * for the time left.
         */
        if (rv == APR_SUCCESS && !j && !woken && r.nignored) {
            timeout = poll_timeout_left(timeout, deadline);
            continue;
        }

        /* Without APR_POLLSET_WAKEABLE, the wakeup alone comes from an add.
         * Poll again, with the added descriptor.
         */
        if (!woken || j || (pollset->flags & APR_POLLSET_WAKEABLE)) {
            break;
        }
        timeout = poll_timeout_left(timeout, deadline);
    }

    *num = j;
    return rv;
}

/* apr_pollset_poller_poll() selects copies of the fd_sets, taken under the
 * lock, and finds the ready descriptors in the set's own query set.
 */
static apr_status_t impl_pollset_poller_poll(apr_pollset_poller_t *poller,
                                             apr_interval_time_t timeout,
                                             apr_int32_t *num)
{
    apr_pollset_t *pollset = poller->pollset;
    select_set_t *set = pollset->p->set;
    apr_interval_time_t deadline = poll_deadline(timeout);
    select_set_ready_t r;
    apr_status_t rv;
    apr_int32_t j, k;
    int woken;

    for (;;) {
        j = 0;
        woken = 0;
        /* Locked on return, whatever the result (see select_set_poll()) */
        rv = select_set_poll(set, timeout, deadline, 0, &r);
        if (rv == APR_SUCCESS) {
            /* Only the descriptors still in the set and not added since.  One
             * added meanwhile is selected by the next call.
             */
            while (j < poller->max
                   && (k = select_set_next(set, &r)) != SELECT_SET_DONE) {
                if (k == SELECT_SET_WAKEUP) {
                    pollset_drain_wakeup(pollset);
                    woken = 1;
                    continue;
                }
                poller->results[j] = set->query_set[k];
                poller->results[j].rtnevents = r.rtnevents;
                j++;
            }
            /* EINTR for the wakeup alone, SUCCESS with no descriptor for the
             * events consumed here
             */
            rv = (j || !woken) ? APR_SUCCESS : APR_EINTR;
        }
        select_set_unlock(set);

        /* Ignored urgent data alone woke the poll up (Windows): poll again
         * for the time left.
         */
        if (rv == APR_SUCCESS && !j && !woken && r.nignored) {
            timeout = poll_timeout_left(timeout, deadline);
            continue;
        }

        /* Without APR_POLLSET_WAKEABLE, the wakeup alone comes from an add.
         * Poll again, with the added descriptor.
         */
        if (!woken || j || (pollset->flags & APR_POLLSET_WAKEABLE)) {
            break;
        }
        timeout = poll_timeout_left(timeout, deadline);
    }

    *num = j;
    return rv;
}

/* The reqevents honored (apr_poll_method_options()) */
#define SELECT_OPTIONS (APR_POLLIN | APR_POLLPRI | APR_POLLOUT | APR_POLLONESHOT)

static const apr_pollset_provider_t impl = {
    impl_pollset_create,
    impl_pollset_add,
    impl_pollset_remove,
    impl_pollset_poll,
    NULL,
    NULL,
    impl_pollset_poller_poll,
    NULL,
    "select",
    APR_POLLSET_SELECT,
    SELECT_OPTIONS
};

const apr_pollset_provider_t *apr_pollset_provider_select = &impl;

/* The pollcb's set is always locked, so adds and removes may come from any
 * thread, and it selects copies of its fd_sets.  None of this applies
 * without APR_HAS_THREADS.  The ready descriptors are collected first, with
 * the stamp of their add.  They are then called back without the lock, each
 * only if the set still holds that stamp.  So a descriptor removed or added
 * again since it was reported is not called back with that report.  The
 * caller's apr_pollfd_t is never read once removed.
 */
struct select_cb_t {
    select_set_t *set;          /* its lock for copy too */
    pollcb_copy_t copy;         /* the batch and the callback's mark */
};

/* After a callback's error, re-arm the APR_POLLONESHOT descriptor of the
 * result res not called back, if the set still holds its add.  This report
 * disarmed it, so it would not be reported again otherwise.  The other
 * descriptors are level-triggered.
 */
static void select_cb_rearm(select_cb_t *cb, const pollcb_copy_result_t *res)
{
    select_set_t *set = cb->set;
    apr_int32_t k = pollcb_copy_find(set->arm_seq, set->nelts, res);
    apr_os_sock_t fd;

    if (k >= 0 && (set->query_set[k].reqevents & APR_POLLONESHOT)
        && select_set_fd(&set->query_set[k], &fd) == APR_SUCCESS) {
        set->disarmed[k] = 0;
        select_set_arm(set, fd, set->query_set[k].reqevents);
    }
}

static apr_status_t impl_pollcb_create(apr_pollcb_t *pollcb,
                                       apr_uint32_t size,
                                       apr_pool_t *p,
                                       apr_uint32_t flags)
{
    select_cb_t *cb;
    apr_status_t rv;

    cb = apr_pcalloc(p, sizeof(*cb));
    /* Always locked: adds and removes may come from any thread */
    rv = select_set_create(&cb->set, size, p,
                           (poll_has_wakeup(APR_POLLSET_SELECT, flags, 1)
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
    pollcb->pollset.select = cb;

    return APR_SUCCESS;
}

static apr_status_t impl_pollcb_add(apr_pollcb_t *pollcb,
                                    apr_pollfd_t *descriptor)
{
    select_cb_t *cb = pollcb->pollset.select;
    apr_status_t rv;
    int wakeup;

    select_set_lock(cb->set);
    rv = select_set_add(cb->set, descriptor, descriptor, &wakeup);
    if (rv == APR_SUCCESS) {
        pollcb_copy_adding(&cb->copy, descriptor->desc.s);
    }
    select_set_unlock(cb->set);

    if (wakeup) {
        pollcb_send_wakeup(pollcb);
    }
    return rv;
}

static apr_status_t impl_pollcb_remove(apr_pollcb_t *pollcb,
                                       apr_pollfd_t *descriptor)
{
    select_cb_t *cb = pollcb->pollset.select;
    /* Read once: the descriptor may change once its callback returns */
    const apr_socket_t *s = descriptor->desc.s;
    int found;

    select_set_lock(cb->set);
    found = select_set_compact(cb->set, s);
    pollcb_copy_wait_called(&cb->copy, s, cb->set->lock);
    select_set_unlock(cb->set);

    return found ? APR_SUCCESS : APR_NOTFOUND;
}

static apr_status_t impl_pollcb_poll(apr_pollcb_t *pollcb,
                                     apr_interval_time_t timeout,
                                     apr_pollcb_cb_t func,
                                     void *baton)
{
    select_cb_t *cb = pollcb->pollset.select;
    select_set_t *set = cb->set;
    apr_interval_time_t deadline = poll_deadline(timeout);
    select_set_ready_t r;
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
        /* Locked on return, whatever the result (see select_set_poll()) */
        rv = select_set_poll(set, timeout, deadline, 1, &r);
        if (rv != APR_SUCCESS) {
            select_set_unlock(set);
            return rv;
        }

        woken = 0;
        cb->copy.nresults = 0;
        while ((k = select_set_next(set, &r)) != SELECT_SET_DONE) {
            if (k == SELECT_SET_WAKEUP) {
                /* Drained once the batch is called back.  After a callback's
                 * error, the wakeup stays for the next call.
                 */
                woken = 1;
                continue;
            }
            pollcb_copy_collect(&cb->copy, set->arm_seq[k], k, r.rtnevents);
        }

        /* Ignored urgent data alone woke the poll up (Windows): poll again
         * for the time left.
         */
        if (!woken && !cb->copy.nresults && r.nignored) {
            select_set_unlock(set);
            timeout = poll_timeout_left(timeout, deadline);
            continue;
        }

        /* Without APR_POLLSET_WAKEABLE, the wakeup alone comes from an add.
         * Poll again, with the added descriptor.
         */
        if (!woken || cb->copy.nresults
            || (pollcb->flags & APR_POLLSET_WAKEABLE)) {
            break;
        }
        select_set_unlock(set);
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

        select_set_unlock(set);
        rv = func(baton, pollfd);
        select_set_lock(set);

        if ((s = pollcb_copy_called(&cb->copy)) != NULL) {
            select_set_compact(set, s);
        }
        if (rv != APR_SUCCESS) {
            /* The rest of the batch is for the next call */
            while (++i < cb->copy.nresults) {
                select_cb_rearm(cb, &cb->copy.results[i]);
            }
            break;
        }
    }

    select_set_unlock(set);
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
    "select",
    APR_POLLSET_SELECT,
    SELECT_OPTIONS
};

const apr_pollcb_provider_t *apr_pollcb_provider_select = &impl_cb;
