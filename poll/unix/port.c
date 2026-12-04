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
#include "apr_hash.h"
#include "apr_arch_file_io.h"
#include "apr_arch_networkio.h"
#include "apr_arch_poll_private.h"
#include "apr_arch_inherit.h"
#if APR_HAS_THREADS
#include "apr_thread_mutex.h"
#endif

#if defined(HAVE_PORT_CREATE)

static apr_int16_t get_event(apr_int16_t event)
{
    apr_int16_t rv = 0;

    if (event & APR_POLLIN)
        rv |= POLLIN;
    if (event & APR_POLLPRI)
        rv |= POLLPRI;
    if (event & APR_POLLOUT)
        rv |= POLLOUT;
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

    return rv;
}


/* What a pollset and a pollcb share.  It holds the event port, the rules to
 * associate and dissociate its descriptors, the wait and the wakeup.  Each
 * keeps its own descriptors beside it, a pollset's elements or the caller's
 * apr_pollfd_t in the user value.
 *
 * A descriptor (PORT_SOURCE_FD) is dissociated from the port once
 * port_getn() returns its event, so its owner associates it again to have it
 * reported again.  The pollset does it with its add ring, and the pollcb
 * after the callback.  This holds for the wakeup pipe too.
 */
struct port_set_t {
    int port_fd;
    /* The polls' (nevents), not the pollers' */
    port_event_t *events;
    unsigned int nevents;
    /* The pollset's or pollcb's wakeup pipe, NULL if not APR_POLLSET_WAKEABLE */
    apr_file_t **wakeup_pipe;
    volatile apr_uint32_t *wakeup_set;
#if APR_HAS_THREADS
    /* The lock of what the pollset or pollcb keeps beside the port, if it
     * needs one, else NULL.  The port itself is thread-safe.
     */
    apr_thread_mutex_t *lock;
#endif
};

#if APR_HAS_THREADS
#define port_set_lock(set) do { \
    if ((set)->lock) { \
        apr_thread_mutex_lock((set)->lock); \
    } \
} while (0)
#define port_set_unlock(set) do { \
    if ((set)->lock) { \
        apr_thread_mutex_unlock((set)->lock); \
    } \
} while (0)
#else
#define port_set_lock(set)   do { } while (0)
#define port_set_unlock(set) do { } while (0)
#endif

/* Create the set of a pollset or a pollcb of size descriptors, with its
 * wakeup pipe if wakeable (else NULL), and a lock if locked.
 */
static apr_status_t port_set_create(port_set_t **ret_set, apr_uint32_t size,
                                    apr_pool_t *p, apr_file_t **wakeup_pipe,
                                    volatile apr_uint32_t *wakeup_set,
                                    int locked)
{
    port_set_t *set;
    int fd, fd_flags;

    fd = port_create();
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
    set->port_fd = fd;
    set->nevents = size;
    set->events = apr_palloc(p, size * sizeof(port_event_t));
    set->wakeup_pipe = wakeup_pipe;
    set->wakeup_set = wakeup_set;

    *ret_set = set;
    return APR_SUCCESS;
}

static void port_set_cleanup(port_set_t *set)
{
    close(set->port_fd);
}

/* Associate fd with the port for reqevents and user, or update its events
 * and user if it is associated already.
 */
static apr_status_t port_set_associate(port_set_t *set, apr_os_sock_t fd,
                                       apr_int16_t reqevents, void *user)
{
    if (port_associate(set->port_fd, PORT_SOURCE_FD, fd,
                       get_event(reqevents), user) < 0) {
        return apr_get_netos_error();
    }
    return APR_SUCCESS;
}

/* Dissociate fd from the port, returning 0 or the errno.  ENOENT means that
 * fd is not associated, either never or since port_getn() returned its
 * event.
 */
static int port_set_dissociate(port_set_t *set, apr_os_sock_t fd)
{
    if (port_dissociate(set->port_fd, PORT_SOURCE_FD, fd) < 0) {
        return errno;
    }
    return 0;
}

/* Wait for at most max events, with a timeout in microseconds, negative for
 * none.  The events go to list and their number to *nget, else it returns
 * APR_TIMEUP or the error.
 */
static apr_status_t port_set_wait(port_set_t *set, port_event_t list[],
                                  unsigned int max, unsigned int *nget,
                                  apr_interval_time_t timeout)
{
    struct timespec tv, *tvptr;
    int ret;
    apr_status_t rv = APR_SUCCESS;

    tvptr = poll_timespec(timeout, &tv);

    *nget = 1; /* wait for one event at least */
    list[0].portev_user = (void *)-1; /* so we can double check that an
                                       * event was returned
                                       */

    ret = port_getn(set->port_fd, list, max, nget, tvptr);
    /* Note: 32-bit port_getn() on Solaris 10 x86 returns large negative
     * values instead of 0 when returning immediately.
     */

    if (ret == -1) {
        rv = apr_get_netos_error();

        switch(rv) {
        case EINTR:
        case ETIME:
            if (*nget > 0 && list[0].portev_user != (void *)-1) {
                /* This confusing API can return an event at the same time
                 * that it reports EINTR or ETIME.  If that occurs, just
                 * report the event.  With EINTR, nget can be > 0 without
                 * any event, so check that portev_user was filled in.
                 *
                 * (Maybe it will be simplified; see thread
                 *   http://mail.opensolaris.org
                 *   /pipermail/networking-discuss/2009-August/011979.html
                 *  This code will still work afterwards.)
                 */
                rv = APR_SUCCESS;
                break;
            }
            if (rv == ETIME) {
                rv = APR_TIMEUP;
            }
        /* fall-through */
        default:
            *nget = 0;
        }
    }
    else if (*nget == 0) {
        rv = APR_TIMEUP;
    }

    return rv;
}

/* Whether the descriptor d is the wakeup pipe */
static APR_INLINE int port_set_is_wakeup(port_set_t *set,
                                         const apr_pollfd_t *d)
{
    return (set->wakeup_pipe
            && d->desc_type == APR_POLL_FILE
            && d->desc.f == set->wakeup_pipe[0]);
}

static APR_INLINE void port_set_drain_wakeup(port_set_t *set)
{
    apr_poll_drain_wakeup_pipe(set->wakeup_set, set->wakeup_pipe);
}

struct apr_pollset_private_t
{
    port_set_t *set;            /* its lock for the rings too */
    apr_pollfd_t *result_set;
    /* A ring containing all of the pollfd_t that are active */
    struct pfd_ring_t query_ring;
    /* A ring containing the pollfd_t that will be added on the
     * next call to apr_pollset_poll().
     */
    struct pfd_ring_t add_ring;
    /* A ring of pollfd_t that have been used, and then _remove'd (or fired
     * one-shot), recycled by the last thread holding them (each event is
     * returned once): see release_elem() and poll_fired()
     */
    struct pfd_ring_t free_ring;
    /* Removed pollfd_t that a poller might still hold (see release_elem()),
     * per epoch: each one goes to the current epoch's dead ring, and each
     * poller counts in the current epoch from poll_begin() to poll_end(); the
     * other epoch's dead ring is recycled once that epoch has no poller left,
     * then it becomes the current one (poll_end()).  Waiting for no poller at
     * all instead might never end with several threads polling.
     */
    struct pfd_ring_t dead_ring[2];
    apr_uint32_t pollers[2];
    unsigned int epoch;
    /* The elements of the APR_POLLONESHOT descriptors in the pollset (on the
     * add or query ring), by descriptor, for apr_pollset_add() to reuse the
     * element of one added again
     */
    apr_hash_t *oneshots;
    /* number of threads in port_getn() (atomic, see apr_pollset_add()) */
    volatile apr_uint32_t waiting;
};

static apr_status_t impl_pollset_cleanup(apr_pollset_t *pollset)
{
    port_set_cleanup(pollset->p->set);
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
    /* Locked for the rings */
    rv = port_set_create(&pollset->p->set, size, p,
                         (flags & APR_POLLSET_WAKEABLE) ? pollset->wakeup_pipe : NULL,
                         &pollset->wakeup_set,
                         (flags & APR_POLLSET_THREADSAFE) != 0);
    if (rv != APR_SUCCESS) {
        pollset->p = NULL;
        return rv;
    }

    pollset->p->result_set = apr_palloc(p, size * sizeof(apr_pollfd_t));

    APR_RING_INIT(&pollset->p->query_ring, pfd_elem_t, link);
    APR_RING_INIT(&pollset->p->add_ring, pfd_elem_t, link);
    APR_RING_INIT(&pollset->p->free_ring, pfd_elem_t, link);
    APR_RING_INIT(&pollset->p->dead_ring[0], pfd_elem_t, link);
    APR_RING_INIT(&pollset->p->dead_ring[1], pfd_elem_t, link);
    pollset->p->oneshots = apr_hash_make(p);

    return APR_SUCCESS;
}

/* With the ring lock held: recycle an element taken out of the pollset, given
 * its port_dissociate() error:
 * - 0: nobody holds it (dissociated, or never associated), recycled now;
 * - ENOENT: the poller whose port_getn() returned it holds it, and recycles
 *   it (see poll_fired());
 * - otherwise (e.g. EBADF, the descriptor closed before being removed): a
 *   poller may or may not hold it, so it waits in the dead ring (see
 *   poll_end()).
 */
static void release_elem(apr_pollset_t *pollset, pfd_elem_t *ep, int err)
{
    ep->on_query_ring = 0;
    if (err == 0) {
        APR_RING_INSERT_TAIL(&(pollset->p->free_ring), ep, pfd_elem_t, link);
    }
    else if (err != ENOENT) {
        ep->dead = 1;
        APR_RING_INSERT_TAIL(&(pollset->p->dead_ring[pollset->p->epoch]), ep,
                             pfd_elem_t, link);
    }
}

/* With the ring lock held: track or untrack the element of an
 * APR_POLLONESHOT descriptor entering or leaving the pollset (a no-op for
 * the others)
 */
static void oneshot_track(apr_pollset_t *pollset, pfd_elem_t *elem, int in)
{
    if (elem->pfd.reqevents & APR_POLLONESHOT) {
        apr_hash_set(pollset->p->oneshots, &elem->pfd.desc.s,
                     sizeof(elem->pfd.desc.s), in ? elem : NULL);
    }
}

/* With the ring lock held: a one-shot descriptor added again while its
 * element is still in the pollset (armed, or fired but not processed yet by
 * the poller whose port_getn() returned it): reuse its element.
 */
static apr_status_t oneshot_readd(apr_pollset_t *pollset, pfd_elem_t *elem,
                                  const apr_pollfd_t *descriptor,
                                  apr_os_sock_t fd)
{
    apr_status_t rv;
    int held, err;

    oneshot_track(pollset, elem, 0);
    elem->pfd = *descriptor;
    if (!elem->on_query_ring) {
        /* On the add ring: associated by the next poll */
        oneshot_track(pollset, elem, 1);
        return APR_SUCCESS;
    }

    /* Associated, or fired and held by a poller (which then keeps it in the
     * pollset, see poll_fired())
     */
    err = port_set_dissociate(pollset->p->set, fd);
    held = (err == ENOENT || elem->rearmed);
    rv = port_set_associate(pollset->p->set, fd, descriptor->reqevents, elem);
    if (rv != APR_SUCCESS) {
        /* Not in the pollset anymore */
        APR_RING_REMOVE(elem, link);
        release_elem(pollset, elem, held ? ENOENT : err);
        return rv;
    }
    if (held) {
        /* (associated again already if added again before, still held) */
        elem->rearmed = 1;
    }
    oneshot_track(pollset, elem, 1);
    return APR_SUCCESS;
}

static apr_status_t impl_pollset_add(apr_pollset_t *pollset,
                                     const apr_pollfd_t *descriptor)
{
    port_set_t *set = pollset->p->set;
    apr_os_sock_t fd;
    pfd_elem_t *elem;
    apr_status_t rv = APR_SUCCESS;

    fd = poll_desc_fd(descriptor);

    port_set_lock(set);

    /* A one-shot descriptor added again reuses its element */
    elem = apr_hash_get(pollset->p->oneshots, &descriptor->desc.s,
                        sizeof(descriptor->desc.s));
    if (elem) {
        rv = oneshot_readd(pollset, elem, descriptor, fd);
        port_set_unlock(set);
        return rv;
    }

    elem = pfd_ring_get(&(pollset->p->free_ring), pollset->pool);
    elem->on_query_ring = 0;
    elem->rearmed = 0;
    elem->dead = 0;
    elem->pfd = *descriptor;

    /* If another thread is polling, notify the kernel immediately; otherwise,
     * wait until the next call to apr_pollset_poll().
     */
    if (apr_atomic_read32(&pollset->p->waiting)) {
        rv = port_set_associate(set, fd, descriptor->reqevents, elem);
        if (rv != APR_SUCCESS) {
            APR_RING_INSERT_TAIL(&(pollset->p->free_ring), elem, pfd_elem_t, link);
        }
        else {
            elem->on_query_ring = 1;
            APR_RING_INSERT_TAIL(&(pollset->p->query_ring), elem, pfd_elem_t, link);
            oneshot_track(pollset, elem, 1);
        }
    }
    else {
        APR_RING_INSERT_TAIL(&(pollset->p->add_ring), elem, pfd_elem_t, link);
        oneshot_track(pollset, elem, 1);
    }

    port_set_unlock(set);

    return rv;
}

static apr_status_t impl_pollset_remove(apr_pollset_t *pollset,
                                        const apr_pollfd_t *descriptor)
{
    port_set_t *set = pollset->p->set;
    apr_os_sock_t fd;
    pfd_elem_t *ep;
    apr_status_t rv = APR_SUCCESS;
    int err = 0;
    int found;

    port_set_lock(set);

    fd = poll_desc_fd(descriptor);

    /* Search the add ring first.  This ring is often shorter,
     * and it often contains the descriptor being removed.
     * (For the common scenario where apr_pollset_poll()
     * returns activity for the descriptor and the descriptor
     * is then removed from the pollset, it will have just
     * been moved to the add ring by apr_pollset_poll().)
     *
     * If it is on the add ring, it isn't associated with the
     * event port yet/anymore.
     */
    ep = pfd_ring_take(&(pollset->p->add_ring), descriptor);
    found = (ep != NULL);
    if (found) {
        oneshot_track(pollset, ep, 0);
        APR_RING_INSERT_TAIL(&(pollset->p->free_ring), ep, pfd_elem_t, link);
    }

    if (!found) {
        err = port_set_dissociate(set, fd);
        if (err) {
            /* The expected case for this failure is that another
             * thread's call to port_getn() returned this fd and
             * disassociated the fd from the event port, and
             * impl_pollset_poll() is blocked on the ring lock,
             * which this thread holds.
             */
            rv = APR_NOTFOUND;
        }

        ep = pfd_ring_take(&(pollset->p->query_ring), descriptor);
        if (ep) {
            oneshot_track(pollset, ep, 0);
            /* A rearmed element is held, even when dissociated */
            release_elem(pollset, ep, ep->rearmed ? ENOENT : err);
            if (ENOENT == err) {
                rv = APR_SUCCESS;
            }
        }
    }

    port_set_unlock(set);

    return rv;
}

/* Before port_getn(), with the ring lock held: associate the descriptors of
 * the add ring with the event port, and count this poller in waiting (until
 * port_getn() returns) and in the current epoch, returned in *epoch (until
 * poll_end()).
 */
static apr_status_t poll_begin(apr_pollset_t *pollset, unsigned int *epoch)
{
    apr_os_sock_t fd;
    pfd_elem_t *ep;
    apr_status_t rv = APR_SUCCESS;

    apr_atomic_inc32(&pollset->p->waiting);

    while (!APR_RING_EMPTY(&(pollset->p->add_ring), pfd_elem_t, link)) {
        ep = APR_RING_FIRST(&(pollset->p->add_ring));
        APR_RING_REMOVE(ep, link);

        fd = poll_desc_fd(&ep->pfd);

        rv = port_set_associate(pollset->p->set, fd, ep->pfd.reqevents, ep);
        if (rv != APR_SUCCESS) {
            oneshot_track(pollset, ep, 0);
            APR_RING_INSERT_TAIL(&(pollset->p->free_ring), ep, pfd_elem_t, link);
            break;
        }

        ep->on_query_ring = 1;
        APR_RING_INSERT_TAIL(&(pollset->p->query_ring), ep, pfd_elem_t, link);
    }

    if (rv != APR_SUCCESS) {
        apr_atomic_dec32(&pollset->p->waiting);
    }
    else {
        /* counted before port_getn(): what it returns must not be recycled
         * from the dead ring until this poller's poll_end()
         */
        *epoch = pollset->p->epoch;
        pollset->p->pollers[*epoch]++;
    }
    return rv;
}

/* After port_getn() returned it, with the ring lock held: return whether the
 * element is still in the pollset, and dispose of it:
 * - removed meanwhile: this poller held it last and recycles it, unless it's
 *   in the dead ring (see release_elem());
 * - associated again by apr_pollset_add() meanwhile (rearmed, see
 *   oneshot_readd()): left as is;
 * - APR_POLLONESHOT: recycled (a new element if added again);
 * - otherwise: moved to the add ring, associated again by the next poll.
 * The element stays valid until the ring lock is released.
 */
static int poll_fired(apr_pollset_t *pollset, pfd_elem_t *ep)
{
    if (!ep->on_query_ring) {
        if (!ep->dead) {
            APR_RING_INSERT_TAIL(&(pollset->p->free_ring), ep,
                                 pfd_elem_t, link);
        }
        return 0;
    }
    if (ep->rearmed) {
        ep->rearmed = 0;
        return 1;
    }
    APR_RING_REMOVE(ep, link);
    ep->on_query_ring = 0;
    if (ep->pfd.reqevents & APR_POLLONESHOT) {
        oneshot_track(pollset, ep, 0);
        APR_RING_INSERT_TAIL(&(pollset->p->free_ring), ep, pfd_elem_t, link);
    }
    else {
        APR_RING_INSERT_TAIL(&(pollset->p->add_ring), ep, pfd_elem_t, link);
    }
    return 1;
}

/* After processing the events, with the ring lock held: the poller leaves
 * its epoch, and once the other epoch has no poller left (none can hold its
 * dead elements anymore), its dead ring is recycled and it becomes the
 * current epoch.
 */
static void poll_end(apr_pollset_t *pollset, unsigned int epoch)
{
    unsigned int other = !pollset->p->epoch;

    pollset->p->pollers[epoch]--;
    if (pollset->p->pollers[other] == 0) {
        APR_RING_CONCAT(&(pollset->p->free_ring),
                        &(pollset->p->dead_ring[other]), pfd_elem_t, link);
        pollset->p->epoch = other;
    }
}

static apr_status_t impl_pollset_poll(apr_pollset_t *pollset,
                                      apr_interval_time_t timeout,
                                      apr_int32_t *num,
                                      const apr_pollfd_t **descriptors)
{
    port_set_t *set = pollset->p->set;
    unsigned int nget, i, epoch;
    apr_int32_t j;
    pfd_elem_t *ep;
    apr_status_t rv;

    *num = 0;

    port_set_lock(set);
    rv = poll_begin(pollset, &epoch);
    port_set_unlock(set);
    if (rv != APR_SUCCESS) {
        return rv;
    }

    rv = port_set_wait(set, set->events, set->nevents, &nget, timeout);

    /* decrease the waiting ASAP to reduce the window for calling
       port_associate within apr_pollset_add() */
    apr_atomic_dec32(&pollset->p->waiting);

    port_set_lock(set);

    for (i = 0, j = 0; i < nget; i++) {
        ep = (pfd_elem_t *)set->events[i].portev_user;
        if (!poll_fired(pollset, ep)) {
            continue; /* removed meanwhile */
        }
        if (port_set_is_wakeup(set, &ep->pfd)) {
            port_set_drain_wakeup(set);
            rv = APR_EINTR;
        }
        else {
            pollset->p->result_set[j] = ep->pfd;
            pollset->p->result_set[j].rtnevents =
                get_revent(set->events[i].portev_events);
            j++;
        }
    }
    if ((*num = j)) { /* any event besides wakeup pipe? */
        rv = APR_SUCCESS;
        if (descriptors) {
            *descriptors = pollset->p->result_set;
        }
    }

    poll_end(pollset, epoch);

    port_set_unlock(set);

    return rv;
}

/* apr_pollset_poller_poll(): the events and results in the poller's arrays,
 * the pollset's elements handled under the ring lock, the wakeup pipe
 * drained.
 */
static apr_status_t impl_pollset_poller_create(apr_pollset_poller_t *poller,
                                               apr_pool_t *p)
{
    poller->buf = apr_palloc(p, poller->max * sizeof(port_event_t));
    return APR_SUCCESS;
}

static apr_status_t impl_pollset_poller_poll(apr_pollset_poller_t *poller,
                                             apr_interval_time_t timeout,
                                             apr_int32_t *num)
{
    apr_pollset_t *pollset = poller->pollset;
    port_set_t *set = pollset->p->set;
    apr_pollfd_t *results = poller->results;
    port_event_t *events = poller->buf;
    unsigned int nget, i, epoch;
    apr_int32_t j;
    pfd_elem_t *ep;
    apr_status_t rv;
    int woken = 0;

    *num = 0;

    port_set_lock(set);
    rv = poll_begin(pollset, &epoch);
    port_set_unlock(set);
    if (rv != APR_SUCCESS) {
        return rv;
    }

    rv = port_set_wait(set, events, poller->max, &nget, timeout);

    apr_atomic_dec32(&pollset->p->waiting);

    port_set_lock(set);

    for (i = 0, j = 0; i < nget; i++) {
        ep = (pfd_elem_t *)events[i].portev_user;
        if (!poll_fired(pollset, ep)) {
            continue; /* removed meanwhile */
        }
        if (port_set_is_wakeup(set, &ep->pfd)) {
            port_set_drain_wakeup(set);
            woken = 1;
        }
        else {
            results[j] = ep->pfd;
            results[j].rtnevents = get_revent(events[i].portev_events);
            j++;
        }
    }

    poll_end(pollset, epoch);

    port_set_unlock(set);

    if ((*num = j)) {
        return APR_SUCCESS;
    }
    if (woken) {
        return APR_EINTR; /* the wakeup alone */
    }
    if (nget) {
        return APR_SUCCESS; /* events consumed here */
    }
    return (rv == APR_SUCCESS) ? APR_TIMEUP : rv;
}

/* The reqevents honored (apr_poll_method_options()) */
#define PORT_OPTIONS (APR_POLLIN | APR_POLLPRI | APR_POLLOUT | APR_POLLONESHOT)

static const apr_pollset_provider_t impl = {
    impl_pollset_create,
    impl_pollset_add,
    impl_pollset_remove,
    impl_pollset_poll,
    impl_pollset_poller_create,
    impl_pollset_poller_poll,
    impl_pollset_cleanup,
    "port",
    APR_POLLSET_PORT,
    PORT_OPTIONS
};

const apr_pollset_provider_t *apr_pollset_provider_port = &impl;

static apr_status_t impl_pollcb_cleanup(apr_pollcb_t *pollcb)
{
    port_set_cleanup(pollcb->pollset.port);
    return APR_SUCCESS;
}

static apr_status_t impl_pollcb_create(apr_pollcb_t *pollcb,
                                       apr_uint32_t size,
                                       apr_pool_t *p,
                                       apr_uint32_t flags)
{
    return port_set_create(&pollcb->pollset.port, size, p,
                           (flags & APR_POLLSET_WAKEABLE) ? pollcb->wakeup_pipe : NULL,
                           &pollcb->wakeup_set, 0);
}

static apr_status_t impl_pollcb_add(apr_pollcb_t *pollcb,
                                    apr_pollfd_t *descriptor)
{
    return port_set_associate(pollcb->pollset.port, poll_desc_fd(descriptor),
                              descriptor->reqevents, descriptor);
}

static apr_status_t impl_pollcb_remove(apr_pollcb_t *pollcb,
                                       apr_pollfd_t *descriptor)
{
    if (port_set_dissociate(pollcb->pollset.port, poll_desc_fd(descriptor))) {
        return APR_NOTFOUND;
    }
    return APR_SUCCESS;
}

static apr_status_t impl_pollcb_poll(apr_pollcb_t *pollcb,
                                     apr_interval_time_t timeout,
                                     apr_pollcb_cb_t func,
                                     void *baton)
{
    port_set_t *set = pollcb->pollset.port;
    apr_status_t rv;
    unsigned int nget, i;

    rv = port_set_wait(set, set->events, set->nevents, &nget, timeout);

    for (i = 0; i < nget; i++) {
        apr_pollfd_t *pollfd = (apr_pollfd_t *)(set->events[i].portev_user);

        if (port_set_is_wakeup(set, pollfd)) {
            port_set_drain_wakeup(set);
            return APR_EINTR;
        }

        pollfd->rtnevents = get_revent(set->events[i].portev_events);

        rv = func(baton, pollfd);
        if (rv) {
            return rv;
        }
        /* Re-associate it (fired ones are dissociated by the port),
         * unless one-shot: then it's the next apr_pollcb_add()'s.
         */
        if (!(pollfd->reqevents & APR_POLLONESHOT)) {
            rv = apr_pollcb_add(pollcb, pollfd);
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
    "port",
    APR_POLLSET_PORT,
    PORT_OPTIONS
};

const apr_pollcb_provider_t *apr_pollcb_provider_port = &impl_cb;

#endif /* HAVE_PORT_CREATE */
