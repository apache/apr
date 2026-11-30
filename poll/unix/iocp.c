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

#if defined(WIN32)

#include <stdlib.h>

#define WAKEUP_COMPLETION_KEY ((ULONG_PTR)-1)

typedef struct iocp_ctx_t {
    struct iocp_engine_t *engine;
    const apr_pollfd_t *pfd;
    apr_pollfd_t pfd_copy;
    WSAEVENT event;
    PTP_WAIT wait_obj;
    volatile LONG active;
    volatile LONG generation;
    volatile LONG pollout_queued;
    APR_RING_ENTRY(iocp_ctx_t) link;
} iocp_ctx_t;

APR_RING_HEAD(iocp_ctx_ring_t, iocp_ctx_t);

typedef struct iocp_engine_t {
    HANDLE iocp;
    OVERLAPPED_ENTRY *entries;
    ULONG max_entries;
    int nocopy;
    CRITICAL_SECTION lock;
    struct iocp_ctx_ring_t active_ring;
    struct iocp_ctx_ring_t free_ring;
} iocp_engine_t;

struct apr_pollset_private_t {
    iocp_engine_t engine;
    apr_pollfd_t *result_set;
};

struct apr_pollcb_iocp_t {
    iocp_engine_t engine;
};

static long apr_to_wsa_events(apr_int16_t reqevents)
{
    long lNetworkEvents = 0;

    if (reqevents & APR_POLLIN) {
        lNetworkEvents |= FD_READ | FD_ACCEPT | FD_CLOSE;
    }
    if (reqevents & APR_POLLOUT) {
        lNetworkEvents |= FD_WRITE | FD_CONNECT;
    }
    if (reqevents & APR_POLLPRI) {
        lNetworkEvents |= FD_OOB;
    }

    return lNetworkEvents;
}

static apr_int16_t wsa_to_apr_events(const WSANETWORKEVENTS *ne)
{
    apr_int16_t rtnevents = 0;

    if (ne->lNetworkEvents & (FD_READ | FD_ACCEPT)) {
        rtnevents |= APR_POLLIN;
    }
    if (ne->lNetworkEvents & (FD_WRITE | FD_CONNECT)) {
        rtnevents |= APR_POLLOUT;
    }
    if (ne->lNetworkEvents & FD_OOB) {
        rtnevents |= APR_POLLPRI;
    }
    if (ne->lNetworkEvents & FD_CLOSE) {
        rtnevents |= APR_POLLHUP;
        if (ne->iErrorCode[FD_CLOSE_BIT] != 0) {
            rtnevents |= APR_POLLERR;
        }
    }

    return rtnevents;
}

static int socket_is_writable(SOCKET s)
{
    fd_set wfds;
    struct timeval tv = { 0, 0 };

    FD_ZERO(&wfds);
    FD_SET(s, &wfds);

    if (select(0, NULL, &wfds, NULL, &tv) > 0 && FD_ISSET(s, &wfds)) {
        return 1;
    }
    return 0;
}

static void engine_prime_pollout(iocp_engine_t *engine)
{
    iocp_ctx_t *ctx;

    /*
     * Windows triggers a writable event when the write buffer is full,
     * rather than when the write buffer has space.
     *
     * To make IOCP aligned with APR, we look for sockets that want
     * write events, and if there is space in the buffer we tell
     * IOCP to trigger an event anyway with PostQueuedCompletionStatus().
     */

    EnterCriticalSection(&engine->lock);
    APR_RING_FOREACH(ctx, &engine->active_ring, iocp_ctx_t, link) {
        if ((ctx->pfd->reqevents & APR_POLLOUT) &&
            InterlockedCompareExchange(&ctx->active, 1, 1) == 1 &&
            InterlockedCompareExchange(&ctx->pollout_queued, 1, 0) == 0) {
            if (socket_is_writable(ctx->pfd->desc.s->socketdes)) {
                LONG gen = InterlockedCompareExchange(&ctx->generation, 0, 0);
                DWORD payload = (((DWORD)(gen & 0xFFFF)) << 16) |
                    ((DWORD)(APR_POLLOUT & 0xFFFF));
                PostQueuedCompletionStatus(engine->iocp,
                                           payload,
                                           (ULONG_PTR)ctx,
                                           NULL);
            }
            else {
                InterlockedExchange(&ctx->pollout_queued, 0);
            }
        }
    }
    LeaveCriticalSection(&engine->lock);
}

static VOID CALLBACK iocp_wait_callback(PTP_CALLBACK_INSTANCE instance,
                                        PVOID context,
                                        PTP_WAIT wait,
                                        TP_WAIT_RESULT wait_result)
{
    iocp_ctx_t *ctx = (iocp_ctx_t *)context;
    WSANETWORKEVENTS ne;
    apr_int16_t rtnevents;
    LONG gen;

    if (InterlockedCompareExchange(&ctx->active, 1, 1) == 0) {
        return;
    }

    gen = InterlockedCompareExchange(&ctx->generation, 0, 0);

    if (WSAEnumNetworkEvents(ctx->pfd->desc.s->socketdes, ctx->event, &ne) == SOCKET_ERROR) {
        rtnevents = APR_POLLERR;
    }
    else {
        rtnevents = wsa_to_apr_events(&ne);
        /* Mask to requested events while always allowing HUP/ERR through */
        rtnevents &= (ctx->pfd->reqevents | APR_POLLHUP | APR_POLLERR | APR_POLLNVAL);
    }

    /* Avoid posting a duplicate APR_POLLOUT if engine_prime_pollout() already
     * has an APR_POLLOUT packet in flight on the IOCP queue. */
    if (rtnevents & APR_POLLOUT) {
        if (InterlockedCompareExchange(&ctx->pollout_queued, 1, 0) != 0) {
            rtnevents &= ~APR_POLLOUT;
        }
    }

    if (rtnevents != 0 && InterlockedCompareExchange(&ctx->active, 1, 1) == 1) {
        DWORD payload = (((DWORD)(gen & 0xFFFF)) << 16) | ((DWORD)(rtnevents & 0xFFFF));
        PostQueuedCompletionStatus(ctx->engine->iocp,
                                   payload,
                                   (ULONG_PTR)ctx,
                                   NULL);
    }

    /* Re-arm wait if still active (level-triggered semantics) */
    if (InterlockedCompareExchange(&ctx->active, 1, 1) == 1) {
        SetThreadpoolWait(ctx->wait_obj, ctx->event, NULL);
    }
}

static void destroy_ctx(iocp_ctx_t *ctx)
{
    if (ctx->wait_obj) {
        SetThreadpoolWait(ctx->wait_obj, NULL, NULL);
        WaitForThreadpoolWaitCallbacks(ctx->wait_obj, TRUE);
        CloseThreadpoolWait(ctx->wait_obj);
    }
    if (ctx->event != WSA_INVALID_EVENT) {
        WSACloseEvent(ctx->event);
    }
    free(ctx);
}

static apr_status_t engine_init(iocp_engine_t *engine,
                                apr_uint32_t size,
                                apr_pool_t *p,
                                apr_uint32_t flags)
{
    engine->iocp = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 0);
    if (engine->iocp == NULL) {
        return apr_get_os_error();
    }

    engine->max_entries = size;
    engine->entries = apr_palloc(p, size * sizeof(OVERLAPPED_ENTRY));
    engine->nocopy = (flags & APR_POLLSET_NOCOPY) ? 1 : 0;

    InitializeCriticalSection(&engine->lock);
    APR_RING_INIT(&engine->active_ring, iocp_ctx_t, link);
    APR_RING_INIT(&engine->free_ring, iocp_ctx_t, link);

    return APR_SUCCESS;
}

static void engine_cleanup(iocp_engine_t *engine)
{
    iocp_ctx_t *ctx, *next;
    struct iocp_ctx_ring_t cleanup_ring;

    if (!engine || engine->iocp == NULL) {
        return;
    }

    APR_RING_INIT(&cleanup_ring, iocp_ctx_t, link);

    EnterCriticalSection(&engine->lock);

    APR_RING_FOREACH_SAFE(ctx, next, &engine->active_ring, iocp_ctx_t, link) {
        APR_RING_REMOVE(ctx, link);
        InterlockedExchange(&ctx->active, 0);
        if (ctx->pfd && ctx->pfd->desc.s &&
            ctx->pfd->desc.s->socketdes != INVALID_SOCKET) {
            WSAEventSelect(ctx->pfd->desc.s->socketdes, NULL, 0);
        }
        APR_RING_INSERT_TAIL(&cleanup_ring, ctx, iocp_ctx_t, link);
    }

    APR_RING_FOREACH_SAFE(ctx, next, &engine->free_ring, iocp_ctx_t, link) {
        APR_RING_REMOVE(ctx, link);
        APR_RING_INSERT_TAIL(&cleanup_ring, ctx, iocp_ctx_t, link);
    }

    LeaveCriticalSection(&engine->lock);

    /* Destroy contexts outside the lock so WaitForThreadpoolWaitCallbacks
     * never blocks while holding engine->lock. */
    APR_RING_FOREACH_SAFE(ctx, next, &cleanup_ring, iocp_ctx_t, link) {
        APR_RING_REMOVE(ctx, link);
        destroy_ctx(ctx);
    }

    DeleteCriticalSection(&engine->lock);

    CloseHandle(engine->iocp);
    engine->iocp = NULL;
}

static apr_status_t engine_add(iocp_engine_t *engine,
                               const apr_pollfd_t *descriptor)
{
    iocp_ctx_t *ctx = NULL;
    long lNetworkEvents;

    if (!descriptor || descriptor->desc_type != APR_POLL_SOCKET ||
        !descriptor->desc.s || descriptor->desc.s->socketdes == INVALID_SOCKET) {
        return APR_EBADF;
    }

    EnterCriticalSection(&engine->lock);
    if (!APR_RING_EMPTY(&engine->free_ring, iocp_ctx_t, link)) {
        ctx = APR_RING_FIRST(&engine->free_ring);
        APR_RING_REMOVE(ctx, link);
    }
    LeaveCriticalSection(&engine->lock);

    if (!ctx) {

        ctx = calloc(1, sizeof(*ctx));
        if (!ctx) {
            return APR_ENOMEM;
        }

        ctx->event = WSACreateEvent();
        if (ctx->event == WSA_INVALID_EVENT) {
            free(ctx);
            return apr_get_netos_error();
        }

        ctx->wait_obj = CreateThreadpoolWait(iocp_wait_callback, ctx, NULL);
        if (!ctx->wait_obj) {
            WSACloseEvent(ctx->event);
            free(ctx);
            return apr_get_os_error();
        }
    }

    ctx->engine = engine;
    if (engine->nocopy) {
        ctx->pfd = descriptor;
    }
    else {
        ctx->pfd_copy = *descriptor;
        ctx->pfd = &ctx->pfd_copy;
    }

    InterlockedIncrement(&ctx->generation);
    InterlockedExchange(&ctx->pollout_queued, 0);
    InterlockedExchange(&ctx->active, 1);

    lNetworkEvents = apr_to_wsa_events(descriptor->reqevents);
    if (WSAEventSelect(descriptor->desc.s->socketdes, ctx->event, lNetworkEvents) == SOCKET_ERROR) {

        InterlockedExchange(&ctx->active, 0);

        EnterCriticalSection(&engine->lock);
        APR_RING_INSERT_TAIL(&engine->free_ring, ctx, iocp_ctx_t, link);
        LeaveCriticalSection(&engine->lock);

        return apr_get_netos_error();
    }

    EnterCriticalSection(&engine->lock);
    APR_RING_INSERT_TAIL(&engine->active_ring, ctx, iocp_ctx_t, link);
    LeaveCriticalSection(&engine->lock);

    SetThreadpoolWait(ctx->wait_obj, ctx->event, NULL);

    return APR_SUCCESS;
}

static apr_status_t engine_remove(iocp_engine_t *engine,
                                  const apr_pollfd_t *descriptor)
{
    iocp_ctx_t *ctx, *found = NULL;

    if (!descriptor || descriptor->desc_type != APR_POLL_SOCKET ||
        !descriptor->desc.s) {
        return APR_EBADF;
    }

    EnterCriticalSection(&engine->lock);
    APR_RING_FOREACH(ctx, &engine->active_ring, iocp_ctx_t, link) {
        if (ctx->pfd->desc.s == descriptor->desc.s) {
            APR_RING_REMOVE(ctx, link);
            found = ctx;
            break;
        }
    }
    LeaveCriticalSection(&engine->lock);

    if (!found) {
        return APR_NOTFOUND;
    }

    InterlockedExchange(&found->active, 0);
    InterlockedIncrement(&found->generation);
    InterlockedExchange(&found->pollout_queued, 0);

    if (descriptor->desc.s->socketdes != INVALID_SOCKET) {
        WSAEventSelect(descriptor->desc.s->socketdes, NULL, 0);
    }

    SetThreadpoolWait(found->wait_obj, NULL, NULL);
    WaitForThreadpoolWaitCallbacks(found->wait_obj, TRUE);
    WSAResetEvent(found->event);

    EnterCriticalSection(&engine->lock);
    APR_RING_INSERT_TAIL(&engine->free_ring, found, iocp_ctx_t, link);
    LeaveCriticalSection(&engine->lock);

    return APR_SUCCESS;
}

static apr_status_t engine_wakeup(iocp_engine_t *engine)
{
    if (!PostQueuedCompletionStatus(engine->iocp, 0, WAKEUP_COMPLETION_KEY, NULL)) {
        return apr_get_os_error();
    }

    return APR_SUCCESS;
}

static apr_status_t impl_pollset_cleanup(void *data)
{
    apr_pollset_t *pollset = (apr_pollset_t *)data;

    if (pollset->p) {
        engine_cleanup(&pollset->p->engine);
    }

    return APR_SUCCESS;
}

static apr_status_t impl_pollset_create(apr_pollset_t *pollset,
                                        apr_uint32_t size,
                                        apr_pool_t *p,
                                        apr_uint32_t flags)
{
    apr_status_t rv;
    apr_pollset_private_t *priv;

    if (flags & APR_POLLSET_WAKEABLE) {
        /* Add room for wakeup descriptor */
        size++;
        pollset->nalloc = size;
    }

    priv = apr_pcalloc(p, sizeof(apr_pollset_private_t));
    rv = engine_init(&priv->engine, size, p, flags);
    if (rv != APR_SUCCESS) {
        return rv;
    }

    priv->result_set = apr_palloc(p, size * sizeof(apr_pollfd_t));
    pollset->p = priv;

    return APR_SUCCESS;
}

static apr_status_t impl_pollset_add(apr_pollset_t *pollset, const apr_pollfd_t *descriptor)
{
    return engine_add(&pollset->p->engine, descriptor);
}

static apr_status_t impl_pollset_remove(apr_pollset_t *pollset, const apr_pollfd_t *descriptor)
{
    return engine_remove(&pollset->p->engine, descriptor);
}

static apr_status_t impl_pollset_poll(apr_pollset_t *pollset, apr_interval_time_t timeout,
                                      apr_int32_t *num, const apr_pollfd_t **descriptors)
{
    apr_pollset_private_t *priv = pollset->p;
    iocp_engine_t *engine = &priv->engine;

    DWORD timeout_ms;
    ULONG num_removed = 0;
    ULONG i;
    apr_int32_t j = 0;
    apr_status_t rv = APR_SUCCESS;

    *num = 0;
    if (timeout < 0) {
        timeout_ms = INFINITE;
    }
    else {
        timeout_ms = (DWORD)((timeout + 999) / 1000);
    }

    engine_prime_pollout(engine);

    if (!GetQueuedCompletionStatusEx(engine->iocp,
                                     engine->entries,
                                     engine->max_entries,
                                     &num_removed,
                                     timeout_ms,
                                     FALSE)) {

        DWORD err = GetLastError();
        if (err == WAIT_TIMEOUT) {
            return APR_TIMEUP;
        }

        return apr_get_os_error();
    }

    for (i = 0; i < num_removed; i++) {

        OVERLAPPED_ENTRY *entry;
        iocp_ctx_t *ctx;

        LONG current_gen;
        LONG packet_gen;

        entry = &engine->entries[i];
        if (entry->lpCompletionKey == WAKEUP_COMPLETION_KEY) {
            rv = APR_EINTR;
            continue;
        }

        ctx = (iocp_ctx_t *)entry->lpCompletionKey;
        current_gen = InterlockedCompareExchange(&ctx->generation, 0, 0);
        packet_gen = (LONG)((entry->dwNumberOfBytesTransferred >> 16) & 0xFFFF);

        if (InterlockedCompareExchange(&ctx->active, 1, 1) == 1 &&
                                       (current_gen & 0xFFFF) == packet_gen) {

            priv->result_set[j] = *(ctx->pfd);
            priv->result_set[j].rtnevents = (apr_int16_t)(entry->dwNumberOfBytesTransferred & 0xFFFF);

            if (priv->result_set[j].rtnevents & APR_POLLOUT) {
                InterlockedExchange(&ctx->pollout_queued, 0);
            }

            j++;
        }
    }

    *num = j;
    if (descriptors && j > 0) {
        *descriptors = priv->result_set;
    }
    if (j > 0) {
        return APR_SUCCESS;
    }

    return rv;
}

static apr_status_t impl_pollset_wakeup(apr_pollset_t *pollset)
{
    return engine_wakeup(&pollset->p->engine);
}

static const apr_pollset_provider_t impl_pollset_iocp = {
    impl_pollset_create,
    impl_pollset_add,
    impl_pollset_remove,
    impl_pollset_poll,
    impl_pollset_wakeup,
    NULL,
    NULL,
    impl_pollset_cleanup,
    "iocp"
};

const apr_pollset_provider_t *apr_pollset_provider_iocp = &impl_pollset_iocp;


static apr_status_t impl_pollcb_cleanup(void *data)
{
    apr_pollcb_t *pollcb = (apr_pollcb_t *)data;
    if (pollcb->pollset.iocp) {
        engine_cleanup(&pollcb->pollset.iocp->engine);
    }
    return APR_SUCCESS;
}

static apr_status_t impl_pollcb_create(apr_pollcb_t *pollcb, apr_uint32_t size,
                                       apr_pool_t *p, apr_uint32_t flags)
{
    apr_status_t rv;

    struct apr_pollcb_iocp_t *iocp;

    iocp = apr_pcalloc(p, sizeof(struct apr_pollcb_iocp_t));

    /* pollcb always uses NOCOPY semantics */
    rv = engine_init(&iocp->engine, size, p, flags | APR_POLLSET_NOCOPY);
    if (rv != APR_SUCCESS) {
        return rv;
    }

    pollcb->pollset.iocp = iocp;

    return APR_SUCCESS;
}

static apr_status_t impl_pollcb_add(apr_pollcb_t *pollcb, apr_pollfd_t *descriptor)
{
    return engine_add(&pollcb->pollset.iocp->engine, descriptor);
}

static apr_status_t impl_pollcb_remove(apr_pollcb_t *pollcb, apr_pollfd_t *descriptor)
{
    return engine_remove(&pollcb->pollset.iocp->engine, descriptor);
}

static apr_status_t impl_pollcb_poll(apr_pollcb_t *pollcb, apr_interval_time_t timeout,
                                     apr_pollcb_cb_t func, void *baton)
{
    iocp_engine_t *engine = &pollcb->pollset.iocp->engine;

    DWORD timeout_ms;
    ULONG num_removed = 0;
    ULONG i;

    apr_status_t rv = APR_SUCCESS;

    if (timeout < 0) {
        timeout_ms = INFINITE;
    }
    else {
        timeout_ms = (DWORD)((timeout + 999) / 1000);
    }

    engine_prime_pollout(engine);

    if (!GetQueuedCompletionStatusEx(engine->iocp,
                                     engine->entries,
                                     engine->max_entries,
                                     &num_removed,
                                     timeout_ms,
                                     FALSE)) {

        DWORD err = GetLastError();
        if (err == WAIT_TIMEOUT) {
            return APR_TIMEUP;
        }

        return apr_get_os_error();
    }

    for (i = 0; i < num_removed; i++) {

        OVERLAPPED_ENTRY *entry;

        iocp_ctx_t *ctx;
        LONG current_gen;
        LONG packet_gen;

        entry = &engine->entries[i];
        if (entry->lpCompletionKey == WAKEUP_COMPLETION_KEY) {
            rv = APR_EINTR;
            continue;
        }

        ctx = (iocp_ctx_t *)entry->lpCompletionKey;
        current_gen = InterlockedCompareExchange(&ctx->generation, 0, 0);
        packet_gen = (LONG)((entry->dwNumberOfBytesTransferred >> 16) & 0xFFFF);

        if (InterlockedCompareExchange(&ctx->active, 1, 1) == 1 &&
                                       (current_gen & 0xFFFF) == packet_gen) {

            apr_pollfd_t pfd = *(ctx->pfd);
            pfd.rtnevents = (apr_int16_t)(entry->dwNumberOfBytesTransferred & 0xFFFF);

            if (pfd.rtnevents & APR_POLLOUT) {
                InterlockedExchange(&ctx->pollout_queued, 0);
            }

            rv = func(baton, &pfd);
            if (rv != APR_SUCCESS) {
                break;
            }
        }
    }

    return rv;
}

static apr_status_t impl_pollcb_wakeup(apr_pollcb_t *pollcb)
{
    return engine_wakeup(&pollcb->pollset.iocp->engine);
}

static const apr_pollcb_provider_t impl_pollcb_iocp = {
    impl_pollcb_create,
    impl_pollcb_add,
    impl_pollcb_remove,
    impl_pollcb_poll,
    impl_pollcb_wakeup,
    impl_pollcb_cleanup,
    "iocp"
};

const apr_pollcb_provider_t *apr_pollcb_provider_iocp = &impl_pollcb_iocp;

#endif /* WIN32 */
