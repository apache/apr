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

#ifndef APR_ARCH_POLL_PRIVATE_H
#define APR_ARCH_POLL_PRIVATE_H

#if HAVE_POLL_H
#include <poll.h>
#elif HAVE_SYS_POLL_H
#include <sys/poll.h>
#endif

#ifdef HAVE_PORT_CREATE
#include <port.h>
#include <sys/port_impl.h>
#endif

#ifdef HAVE_KQUEUE
#include <sys/types.h>
#include <sys/event.h>
#include <sys/time.h>
#endif

#ifdef HAVE_EPOLL
#include <sys/epoll.h>
#endif

#if defined(HAVE_AIO_H) && defined(HAVE_AIO_MSGQ)
#define _AIO_OS390	/* enable a bunch of z/OS aio.h definitions */
#include <aio.h>	/* aiocb	*/
#endif

/* Choose the best method platform specific to use in apr_pollset */
#ifdef HAVE_KQUEUE
#define POLLSET_USES_KQUEUE
#define POLLSET_DEFAULT_METHOD APR_POLLSET_KQUEUE
#elif defined(HAVE_PORT_CREATE)
#define POLLSET_USES_PORT
#define POLLSET_DEFAULT_METHOD APR_POLLSET_PORT
#elif defined(HAVE_EPOLL)
#define POLLSET_USES_EPOLL
#define POLLSET_DEFAULT_METHOD APR_POLLSET_EPOLL
#elif defined(HAVE_AIO_MSGQ)
#define POLLSET_USES_AIO_MSGQ
#define POLLSET_DEFAULT_METHOD APR_POLLSET_AIO_MSGQ
#elif defined(HAVE_POLL)
#define POLLSET_USES_POLL
#define POLLSET_DEFAULT_METHOD APR_POLLSET_POLL
#else
#define POLLSET_USES_SELECT
#define POLLSET_DEFAULT_METHOD APR_POLLSET_SELECT
#endif

#ifdef WIN32
/* apr_poll() uses select(), which reports a failed connect() (in the except
 * set, see select.c), unlike WSAPoll() before Windows 10 2004, while the
 * pollsets and pollcbs favor WSAPoll() (no FD_SETSIZE limit).
 * TODO: use AFD for the pollsets and pollcbs (failed connects reported).
 */
#define POLL_USES_SELECT
#undef POLLSET_DEFAULT_METHOD
#define POLLSET_DEFAULT_METHOD APR_POLLSET_POLL
#else
#ifdef HAVE_POLL
#define POLL_USES_POLL
#else
#define POLL_USES_SELECT
#endif
#endif

#ifdef WIN32
#define WAKEUP_USES_PIPE 0
#else
#define WAKEUP_USES_PIPE 1
#endif

#if defined(POLLSET_USES_KQUEUE) || defined(POLLSET_USES_EPOLL) || defined(POLLSET_USES_PORT) || defined(POLLSET_USES_AIO_MSGQ)

#include "apr_ring.h"

#if APR_HAS_THREADS
#include "apr_thread_mutex.h"
#define pollset_lock_rings() do { \
    if (pollset->flags & APR_POLLSET_THREADSAFE) { \
        apr_thread_mutex_lock(pollset->p->ring_lock); \
    } \
} while (0)
#define pollset_unlock_rings() do { \
    if (pollset->flags & APR_POLLSET_THREADSAFE) { \
        apr_thread_mutex_unlock(pollset->p->ring_lock); \
    } \
} while (0)
#else
#define pollset_lock_rings()    do { } while (0)
#define pollset_unlock_rings()  do { } while (0)
#endif

typedef struct pfd_elem_t pfd_elem_t;

struct pfd_elem_t {
    APR_RING_ENTRY(pfd_elem_t) link;
    apr_pollfd_t pfd;
#ifdef HAVE_PORT_CREATE
   int on_query_ring;
   int rearmed; /* see poll_fired() */
   int dead;    /* see release_elem() */
#endif
};

/* The ring heads of pfd_elem_t */
APR_RING_HEAD(pfd_ring_t, pfd_elem_t);

/* The element of the descriptor d taken off the ring head, or NULL */
static APR_INLINE pfd_elem_t *pfd_ring_take(struct pfd_ring_t *head,
                                            const apr_pollfd_t *d)
{
    pfd_elem_t *ep;

    for (ep = APR_RING_FIRST(head);
         ep != APR_RING_SENTINEL(head, pfd_elem_t, link);
         ep = APR_RING_NEXT(ep, link)) {
        if (ep->pfd.desc.s == d->desc.s) {
            APR_RING_REMOVE(ep, link);
            return ep;
        }
    }
    return NULL;
}

/* An element taken off the free ring head, else allocated from pool */
static APR_INLINE pfd_elem_t *pfd_ring_get(struct pfd_ring_t *head,
                                           apr_pool_t *pool)
{
    pfd_elem_t *ep;

    if (!APR_RING_EMPTY(head, pfd_elem_t, link)) {
        ep = APR_RING_FIRST(head);
        APR_RING_REMOVE(ep, link);
    }
    else {
        ep = apr_palloc(pool, sizeof(pfd_elem_t));
        APR_RING_ELEM_INIT(ep, link);
    }
    return ep;
}

#endif

typedef struct apr_pollset_private_t apr_pollset_private_t;
typedef struct apr_pollset_provider_t apr_pollset_provider_t;
typedef struct apr_pollcb_provider_t apr_pollcb_provider_t;

struct apr_pollset_t
{
    apr_pool_t *pool;
    apr_uint32_t nelts;
    apr_uint32_t nalloc;
    apr_uint32_t flags;
    /* Pipe descriptors used for wakeup */
#if WAKEUP_USES_PIPE
    apr_file_t *wakeup_pipe[2];
#else
    apr_socket_t *wakeup_socket[2];
#endif
    apr_pollfd_t wakeup_pfd;
    volatile apr_uint32_t wakeup_set;
    apr_pollset_private_t *p;
    const apr_pollset_provider_t *provider;
};

#if defined(HAVE_EPOLL)
/* What the epoll method's pollset and pollcb share, and its pollcb
 * (poll/unix/epoll.c)
 */
typedef struct epoll_set_t epoll_set_t;
typedef struct epoll_cb_t epoll_cb_t;
#endif
#if defined(HAVE_KQUEUE)
/* What the kqueue method's pollset and pollcb share, and its pollcb
 * (poll/unix/kqueue.c)
 */
typedef struct kqueue_set_t kqueue_set_t;
typedef struct kqueue_cb_t kqueue_cb_t;
#endif
#if defined(HAVE_PORT_CREATE)
/* What the port method's pollset and pollcb share, and its pollcb
 * (poll/unix/port.c)
 */
typedef struct port_set_t port_set_t;
typedef struct port_cb_t port_cb_t;
#endif
#if defined(HAVE_POLL)
/* What the poll method's pollset and pollcb share, and its pollcb
 * (poll/unix/poll.c)
 */
typedef struct poll_set_t poll_set_t;
typedef struct poll_cb_t poll_cb_t;
#endif
/* What the select method's pollset and pollcb share, and its pollcb
 * (poll/unix/select.c)
 */
typedef struct select_set_t select_set_t;
typedef struct select_cb_t select_cb_t;
#ifdef WIN32
/* What the AFD method's pollset and pollcb share, and its pollcb
 * (poll/win32/afd.c)
 */
typedef struct afd_set_t afd_set_t;
typedef struct afd_cb_t afd_cb_t;
#endif

typedef union {
#if defined(HAVE_EPOLL)
    epoll_cb_t *epoll;
#endif
#if defined(HAVE_PORT_CREATE)
    port_cb_t *port;
#endif
#if defined(HAVE_KQUEUE)
    kqueue_cb_t *kqueue;
#endif
#if defined(HAVE_POLL)
    poll_cb_t *poll;
#endif
    select_cb_t *select;
#ifdef WIN32
    afd_cb_t *afd;
#endif
    void *undef;
} apr_pollcb_pset;

struct apr_pollcb_t {
    apr_pool_t *pool;
    apr_uint32_t nelts;
    apr_uint32_t nalloc;
    apr_uint32_t flags;
    /* Pipe descriptors used for wakeup */
#if WAKEUP_USES_PIPE
    apr_file_t *wakeup_pipe[2];
#else
    apr_socket_t *wakeup_socket[2];
#endif
    apr_pollfd_t wakeup_pfd;
    volatile apr_uint32_t wakeup_set;
    int fd;
    apr_pollcb_pset pollset;
    apr_pollfd_t **copyset;
    const apr_pollcb_provider_t *provider;
};

struct apr_pollset_poller_t {
    apr_pollset_t *pollset;
    apr_int32_t max;
    apr_pollfd_t *results;      /* max */
    void *buf;                  /* the method's (provider->poller_create()) */
};

struct apr_pollset_provider_t {
    apr_status_t (*create)(apr_pollset_t *, apr_uint32_t, apr_pool_t *, apr_uint32_t);
    apr_status_t (*add)(apr_pollset_t *, const apr_pollfd_t *);
    apr_status_t (*remove)(apr_pollset_t *, const apr_pollfd_t *);
    apr_status_t (*poll)(apr_pollset_t *, apr_interval_time_t, apr_int32_t *, const apr_pollfd_t **);
    /* The method's own apr_pollset_wakeup(), in place of the wakeup pipe
     * or socket of poll_has_wakeup().  NULL for the methods using that.
     */
    apr_status_t (*wakeup)(apr_pollset_t *);
    /* NOCOPY pollsets only, poller_poll NULL if not supported (APR_ENOTIMPL),
     * poller_create NULL if the poller needs no buffer
     */
    apr_status_t (*poller_create)(apr_pollset_poller_t *, apr_pool_t *);
    apr_status_t (*poller_poll)(apr_pollset_poller_t *, apr_interval_time_t, apr_int32_t *);
    apr_status_t (*cleanup)(apr_pollset_t *);
    const char *name;
    apr_poll_method_e method;
    /* The reqevents honored (apr_poll_method_options()) */
    apr_int16_t options;
};

struct apr_pollcb_provider_t {
    apr_status_t (*create)(apr_pollcb_t *, apr_uint32_t, apr_pool_t *, apr_uint32_t);
    apr_status_t (*add)(apr_pollcb_t *, apr_pollfd_t *);
    apr_status_t (*remove)(apr_pollcb_t *, apr_pollfd_t *);
    apr_status_t (*poll)(apr_pollcb_t *, apr_interval_time_t, apr_pollcb_cb_t, void *);
    /* As apr_pollset_provider_t's wakeup, for apr_pollcb_wakeup() */
    apr_status_t (*wakeup)(apr_pollcb_t *);
    apr_status_t (*cleanup)(apr_pollcb_t *);
    const char *name;
    apr_poll_method_e method;
    /* The reqevents honored (apr_poll_method_options()) */
    apr_int16_t options;
};

/* The pollset provider of a method, NULL if not available (pollset.c) */
const apr_pollset_provider_t *apr_pollset_provider(apr_pollset_method_e method);

/* The requested events a method must honor, apr_pollset_add() and
 * apr_pollcb_add() failing with APR_ENOTIMPL otherwise (rather than
 * ignoring them as the others)
 */
#define APR_POLL_STRICT_REQEVENTS \
    (APR_POLLONESHOT | APR_POLLET | APR_POLLRDHUP)

/*
 * Private functions used for the implementation of both apr_pollcb_* and
 * apr_pollset_*
 */
#if WAKEUP_USES_PIPE
apr_status_t apr_poll_create_wakeup_pipe(apr_pool_t *pool, apr_pollfd_t *pfd,
                                         apr_file_t **wakeup_pipe);
apr_status_t apr_poll_close_wakeup_pipe(apr_file_t **wakeup_pipe);
apr_status_t apr_poll_send_wakeup_pipe(volatile apr_uint32_t *wakeup_set, apr_file_t **wakeup_pipe);
void apr_poll_drain_wakeup_pipe(volatile apr_uint32_t *wakeup_set, apr_file_t **wakeup_pipe);
#else
apr_status_t apr_poll_create_wakeup_socket(apr_pool_t *pool, apr_pollfd_t *pfd,
                                         apr_socket_t **wakeup_socket);
apr_status_t apr_poll_close_wakeup_socket(apr_socket_t **wakeup_socket);
apr_status_t apr_poll_send_wakeup_socket(volatile apr_uint32_t *wakeup_set, apr_socket_t **wakeup_socket);
void apr_poll_drain_wakeup_socket(volatile apr_uint32_t *wakeup_set, apr_socket_t **wakeup_socket);
#endif

/* Whether a pollset (pollcb 0) or a pollcb (pollcb 1) of the method has the
 * wakeup pipe or socket with these flags.  It has one with
 * APR_POLLSET_WAKEABLE, and with the poll and select methods when another
 * thread may add descriptors while one polls (APR_POLLSET_THREADSAFE
 * pollsets, every pollcb).  These methods poll a copy of the set, so the
 * add wakes the poll up, and on Windows the polled set is never empty.
 * Without APR_POLLSET_WAKEABLE the pipe is internal.  The poll drains it
 * and polls again if nothing else is ready, never returning APR_EINTR.
 */
static APR_INLINE int poll_has_wakeup(apr_poll_method_e method,
                                      apr_uint32_t flags, int pollcb)
{
    if (flags & APR_POLLSET_WAKEABLE) {
        return 1;
    }
#if APR_HAS_THREADS
    if ((method == APR_POLLSET_POLL || method == APR_POLLSET_SELECT)
        && (pollcb || (flags & APR_POLLSET_THREADSAFE))) {
        return 1;
    }
#else
    (void)method;
    (void)pollcb;
#endif
    return 0;
}

/* The deadline of a poll with this timeout, taken at its start on the
 * monotonic clock, for poll_timeout_left().  0 if the timeout isn't
 * positive.
 */
static APR_INLINE apr_interval_time_t
poll_deadline(apr_interval_time_t timeout)
{
    return (timeout > 0) ? apr_time_monotonic() + timeout : 0;
}

/* The timeout left until the deadline of a poll with this timeout, to poll
 * again.  0 once passed, still negative for no timeout.
 */
static APR_INLINE apr_interval_time_t
poll_timeout_left(apr_interval_time_t timeout, apr_interval_time_t deadline)
{
    if (timeout > 0) {
        timeout = deadline - apr_time_monotonic();
        if (timeout < 0) {
            timeout = 0;
        }
    }
    return timeout;
}

/* Whether the descriptor d is the wakeup pipe (or socket) of a WAKEABLE
 * pollset or pollcb, and drain it
 */
static APR_INLINE int pollset_is_wakeup(apr_pollset_t *pollset,
                                        const apr_pollfd_t *d)
{
#if WAKEUP_USES_PIPE
    return ((pollset->flags & APR_POLLSET_WAKEABLE)
            && d->desc_type == APR_POLL_FILE
            && d->desc.f == pollset->wakeup_pipe[0]);
#else
    return ((pollset->flags & APR_POLLSET_WAKEABLE)
            && d->desc_type == APR_POLL_SOCKET
            && d->desc.s == pollset->wakeup_socket[0]);
#endif
}

/* Wake up the threads polling a pollset or pollcb that has the wakeup pipe
 * or socket (see poll_has_wakeup()), written once until drained.  The next
 * function drains it.
 */
static APR_INLINE apr_status_t pollset_send_wakeup(apr_pollset_t *pollset)
{
#if WAKEUP_USES_PIPE
    return apr_poll_send_wakeup_pipe(&pollset->wakeup_set, pollset->wakeup_pipe);
#else
    return apr_poll_send_wakeup_socket(&pollset->wakeup_set,
                                       pollset->wakeup_socket);
#endif
}

static APR_INLINE void pollset_drain_wakeup(apr_pollset_t *pollset)
{
#if WAKEUP_USES_PIPE
    apr_poll_drain_wakeup_pipe(&pollset->wakeup_set, pollset->wakeup_pipe);
#else
    apr_poll_drain_wakeup_socket(&pollset->wakeup_set, pollset->wakeup_socket);
#endif
}

static APR_INLINE int pollcb_is_wakeup(apr_pollcb_t *pollcb,
                                       const apr_pollfd_t *d)
{
#if WAKEUP_USES_PIPE
    return ((pollcb->flags & APR_POLLSET_WAKEABLE)
            && d->desc_type == APR_POLL_FILE
            && d->desc.f == pollcb->wakeup_pipe[0]);
#else
    return ((pollcb->flags & APR_POLLSET_WAKEABLE)
            && d->desc_type == APR_POLL_SOCKET
            && d->desc.s == pollcb->wakeup_socket[0]);
#endif
}

static APR_INLINE apr_status_t pollcb_send_wakeup(apr_pollcb_t *pollcb)
{
#if WAKEUP_USES_PIPE
    return apr_poll_send_wakeup_pipe(&pollcb->wakeup_set, pollcb->wakeup_pipe);
#else
    return apr_poll_send_wakeup_socket(&pollcb->wakeup_set,
                                       pollcb->wakeup_socket);
#endif
}

static APR_INLINE void pollcb_drain_wakeup(apr_pollcb_t *pollcb)
{
#if WAKEUP_USES_PIPE
    apr_poll_drain_wakeup_pipe(&pollcb->wakeup_set, pollcb->wakeup_pipe);
#else
    apr_poll_drain_wakeup_socket(&pollcb->wakeup_set, pollcb->wakeup_socket);
#endif
}

#ifndef WIN32
/* The fd of the descriptor d (a socket's or a file's) */
static APR_INLINE apr_os_sock_t poll_desc_fd(const apr_pollfd_t *d)
{
    return (d->desc_type == APR_POLL_SOCKET) ? d->desc.s->socketdes
                                             : d->desc.f->filedes;
}

/* The socket or file of the descriptor d, to tell descriptors of a same fd
 * apart
 */
static APR_INLINE const void *poll_desc_obj(const apr_pollfd_t *d)
{
    return (d->desc_type == APR_POLL_SOCKET) ? (const void *)d->desc.s
                                             : (const void *)d->desc.f;
}

/* The struct timespec *ts of a timeout in microseconds, or NULL if negative
 * (no timeout)
 */
static APR_INLINE struct timespec *poll_timespec(apr_interval_time_t timeout,
                                                 struct timespec *ts)
{
    if (timeout < 0) {
        return NULL;
    }
    ts->tv_sec = (time_t)apr_time_sec(timeout);
    ts->tv_nsec = (long)apr_time_usec(timeout) * 1000;
    return ts;
}
#endif

#endif /* APR_ARCH_POLL_PRIVATE_H */
