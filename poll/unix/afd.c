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
#include "apr_ring.h"
#include "apr_arch_file_io.h"
#include "apr_arch_networkio.h"
#include "apr_arch_poll_private.h"

#ifdef WIN32

#include "apr_arch_misc.h"
#if APR_HAS_THREADS
#include "apr_thread_mutex.h"
#include "apr_thread_cond.h"
#endif
#include "apr_arch_poll_copy.h"

#include <winternl.h>

/* The AFD method asks AFD, the Ancillary Function Driver for WinSock
 * (afd.sys, the kernel side of Winsock), for the readiness of each socket.
 * It issues an IOCTL_AFD_POLL on a handle to \Device\Afd, like a poll() of
 * one socket, which completes on an I/O completion port owned by the
 * pollset or pollcb.  An AFD poll completes once.  The next poll submits it
 * again if it was returned for a level-triggered socket, not for a one-shot
 * one.  When it has nothing to return, because it was cancelled or the
 * socket was added again, it is submitted again at once.  wepoll, Rust's
 * mio and libuv use AFD the same way.  AFD's interface is not documented
 * and no SDK header declares it, so the definitions below follow theirs.
 *
 * A socket's element has at most one AFD poll outstanding.  The thread that
 * dequeues the completion of that poll owns the element.  Removing a socket
 * cancels its outstanding poll, and the element is recycled by the poller
 * that dequeues the completion, since the driver writes to its OVERLAPPED
 * and poll info until then.  The elements are allocated from the pool,
 * AFD_GROUP_SIZE at once with each AFD handle, and recycled.  The cleanup
 * runs before the pool's memory is freed.  It cancels the outstanding polls,
 * closes the AFD handles and waits for all their completions.
 *
 * A socket closed while its AFD poll is outstanding leaves the set, since
 * the poll completes with AFD_POLL_LOCAL_CLOSE.  A socket closed while its
 * element is idle, such as a level-triggered one waiting for the next poll,
 * leaves the set too if its value isn't reused, since the next AFD poll
 * fails with an invalid handle.  If its value is reused by a new socket,
 * the element leaves the set when the closed socket is removed or when the
 * new one is added, because two open sockets can't share a value.  But if
 * the new socket is not added, the next poll polls it under the closed
 * one's entry.  So a socket must be removed before being closed, as with
 * the poll and select methods (see apr_pollset_remove()).
 */

#define IOCTL_AFD_POLL 0x00012024

#define AFD_POLL_RECEIVE           0x0001
#define AFD_POLL_RECEIVE_EXPEDITED 0x0002
#define AFD_POLL_SEND              0x0004
#define AFD_POLL_DISCONNECT        0x0008
#define AFD_POLL_ABORT             0x0010
#define AFD_POLL_LOCAL_CLOSE       0x0020
#define AFD_POLL_ACCEPT            0x0080
#define AFD_POLL_CONNECT_FAIL      0x0100

typedef struct afd_poll_handle_info_t {
    HANDLE handle;
    ULONG events;
    NTSTATUS status;
} afd_poll_handle_info_t;

typedef struct afd_poll_info_t {
    LARGE_INTEGER timeout;
    ULONG count;
    ULONG exclusive;
    afd_poll_handle_info_t handles[1];
} afd_poll_info_t;

#ifndef NT_SUCCESS
#define NT_SUCCESS(status) (((NTSTATUS)(status)) >= 0)
#endif
#ifndef FILE_OPEN
#define FILE_OPEN 0x00000001
#endif

/* Winsock ioctls for the base provider socket (what AFD knows) under the
 * layered service providers (LSPs)
 */
#ifndef SIO_BSP_HANDLE
#define SIO_BSP_HANDLE 0x4800001B
#endif
#ifndef SIO_BSP_HANDLE_SELECT
#define SIO_BSP_HANDLE_SELECT 0x4800001C
#endif
#ifndef SIO_BSP_HANDLE_POLL
#define SIO_BSP_HANDLE_POLL 0x4800001D
#endif
#ifndef SIO_BASE_HANDLE
#define SIO_BASE_HANDLE 0x48000022
#endif

/* The ntdll functions, loaded at run time */
APR_DECLARE_LATE_DLL_FUNC(DLL_NTDLL, NTSTATUS, NTAPI, NtCreateFile, 0, (
    PHANDLE FileHandle,
    ACCESS_MASK DesiredAccess,
    POBJECT_ATTRIBUTES ObjectAttributes,
    PIO_STATUS_BLOCK IoStatusBlock,
    PLARGE_INTEGER AllocationSize,
    ULONG FileAttributes,
    ULONG ShareAccess,
    ULONG CreateDisposition,
    ULONG CreateOptions,
    PVOID EaBuffer,
    ULONG EaLength),
    (FileHandle, DesiredAccess, ObjectAttributes, IoStatusBlock,
     AllocationSize, FileAttributes, ShareAccess, CreateDisposition,
     CreateOptions, EaBuffer, EaLength));

APR_DECLARE_LATE_DLL_FUNC(DLL_NTDLL, NTSTATUS, NTAPI,
                          NtDeviceIoControlFile, 0, (
    HANDLE FileHandle,
    HANDLE Event,
    PIO_APC_ROUTINE ApcRoutine,
    PVOID ApcContext,
    PIO_STATUS_BLOCK IoStatusBlock,
    ULONG IoControlCode,
    PVOID InputBuffer,
    ULONG InputBufferLength,
    PVOID OutputBuffer,
    ULONG OutputBufferLength),
    (FileHandle, Event, ApcRoutine, ApcContext, IoStatusBlock,
     IoControlCode, InputBuffer, InputBufferLength, OutputBuffer,
     OutputBufferLength));

APR_DECLARE_LATE_DLL_FUNC(DLL_NTDLL, ULONG, WINAPI, RtlNtStatusToDosError, 0, (
    NTSTATUS Status),
    (Status));

/* Each AFD handle is shared by AFD_GROUP_SIZE elements at most, as in
 * wepoll and mio, since the driver keeps the polls of a handle in lists.
 */
#define AFD_GROUP_SIZE 32

/* The completion entries dequeued at once by the cleanup */
#define AFD_CLEANUP_ENTRIES 64

typedef struct afd_group_t afd_group_t;
typedef struct afd_elem_t afd_elem_t;

struct afd_group_t {
    afd_group_t *next;
    HANDLE afd;
    afd_elem_t *elems;      /* its AFD_GROUP_SIZE elements */
    apr_uint32_t count;     /* elements handed out */
};

/* The state of an element's AFD poll */
typedef enum {
    AFD_REQ_NONE,           /* no AFD poll outstanding */
    AFD_REQ_SUBMITTED,      /* an AFD poll outstanding */
    AFD_REQ_CANCELLED       /* outstanding, cancelled (CancelIoEx()) */
} afd_state_e;

struct afd_elem_t {
    /* The AFD poll's OVERLAPPED, first so that a completion's lpOverlapped
     * is the element, and its in/out info.  The driver writes them while
     * the poll is outstanding.
     */
    OVERLAPPED ov;
    afd_poll_info_t info;
    APR_RING_ENTRY(afd_elem_t) link;
    apr_pollfd_t pfd;           /* the descriptor (a copy) */
    apr_pollfd_t *desc;         /* the caller's descriptor (pollcb, NOCOPY
                                 * pollset), returned in place of the copy
                                 */
    SOCKET sock;                /* the descriptor's socket */
    SOCKET base;                /* its base provider socket */
    afd_group_t *group;         /* the AFD handle it polls on */
    ULONG submitted;            /* the AFD events of the outstanding poll */
    apr_uint64_t stamp;         /* incremented by each add */
    afd_state_e state;
    unsigned int in_set :1;     /* in the set (not removed) */
    unsigned int queued :1;     /* on the update ring */
    unsigned int updated :1;    /* added again since its outstanding AFD
                                 * poll was submitted
                                 */
};

APR_RING_HEAD(afd_ring_t, afd_elem_t);

/* What a pollset and a pollcb share */
struct afd_set_t {
    apr_pool_t *pool;
    HANDLE iocp;
    afd_group_t *groups;        /* all of them, the last created first */
    /* The elements in the set, by the descriptor's apr_socket_t and by
     * SOCKET value
     */
    apr_hash_t *elems;
    apr_hash_t *socks;
    /* The level-triggered elements just returned, polled again by the
     * next poll
     */
    struct afd_ring_t update_ring;
    /* The elements recycled */
    struct afd_ring_t free_ring;
    /* AFD polls outstanding (their completion not dequeued yet) */
    apr_uint32_t outstanding;
    /* The wakeup_set of a WAKEABLE pollset or pollcb, else NULL.  It is
     * reset when the wakeup is dequeued.
     */
    volatile apr_uint32_t *wakeup_set;
    /* The completion entries dequeued by a poll, not by a poller */
    OVERLAPPED_ENTRY *entries;
    ULONG nentries;
#if APR_HAS_THREADS
    /* With APR_POLLSET_THREADSAFE, everything above is used under the
     * lock, but the completion port, which is waited for without it
     */
    apr_thread_mutex_t *lock;
#endif
};

/* The pollcb's set is always locked, if APR has threads, so adds and
 * removes may come from any thread.  The signalled descriptors are
 * collected with their element and the stamp of their add.  They are then
 * called back without the lock, each only if its element is still in the
 * set with that stamp.  So a descriptor removed or added again since it
 * was reported is not called back for that report, and the caller's
 * apr_pollfd_t is never read once removed.  The elements are the pool's,
 * recycled but never freed before the cleanup, so a collected one can
 * always be checked.
 */
struct afd_cb_t {
    afd_set_t *set;
    pollcb_copy_t copy;         /* the batch and the callback's mark */
    afd_elem_t **elems;         /* the batch's elements, by the results' k */
};

#if APR_HAS_THREADS
#define afd_lock(set) do { \
    if ((set)->lock) { \
        apr_thread_mutex_lock((set)->lock); \
    } \
} while (0)
#define afd_unlock(set) do { \
    if ((set)->lock) { \
        apr_thread_mutex_unlock((set)->lock); \
    } \
} while (0)
#else
#define afd_lock(set)    do { } while (0)
#define afd_unlock(set)  do { } while (0)
#endif

static apr_status_t afd_status_error(NTSTATUS status)
{
    return APR_FROM_OS_ERROR(apr_winapi_RtlNtStatusToDosError(status));
}

/* The AFD events to poll for the requested events.  APR_POLLIN includes
 * the disconnection, where a read returns the end of file as with poll().
 * The abort, the connection failure (APR_POLLHUP, APR_POLLERR) and the
 * local close, for a closed socket to leave the set, are always polled.
 */
static ULONG get_afd_events(apr_int16_t reqevents)
{
    ULONG events = AFD_POLL_LOCAL_CLOSE | AFD_POLL_ABORT
                   | AFD_POLL_CONNECT_FAIL;

    if (reqevents & APR_POLLIN)
        events |= AFD_POLL_RECEIVE | AFD_POLL_ACCEPT | AFD_POLL_DISCONNECT;
    if (reqevents & APR_POLLPRI)
        events |= AFD_POLL_RECEIVE_EXPEDITED;
    if (reqevents & APR_POLLOUT)
        events |= AFD_POLL_SEND;
    if (reqevents & APR_POLLRDHUP)
        events |= AFD_POLL_DISCONNECT;

    return events;
}

/* The returned events for the AFD events signalled, only those requested
 * plus APR_POLLHUP and APR_POLLERR.  An abort, i.e. a connection reset,
 * returns APR_POLLHUP, APR_POLLERR and APR_POLLIN since a read fails, as
 * with poll() and epoll.
 */
static apr_int16_t get_revents(ULONG events, apr_int16_t reqevents)
{
    apr_int16_t rv = 0;

    if (events & (AFD_POLL_RECEIVE | AFD_POLL_ACCEPT | AFD_POLL_DISCONNECT))
        rv |= APR_POLLIN;
    if (events & AFD_POLL_RECEIVE_EXPEDITED)
        rv |= APR_POLLPRI;
    if (events & AFD_POLL_SEND)
        rv |= APR_POLLOUT;
    if (events & AFD_POLL_DISCONNECT)
        rv |= APR_POLLRDHUP;
    if (events & AFD_POLL_ABORT)
        rv |= APR_POLLHUP | APR_POLLERR | APR_POLLIN;
    if (events & AFD_POLL_CONNECT_FAIL)
        rv |= APR_POLLERR;

    return rv & (reqevents | APR_POLLHUP | APR_POLLERR);
}

/* The layers of providers get_base_socket() goes down at most */
#define AFD_MAX_LAYERS 8

/* The socket of the base provider, the one AFD polls.  SIO_BASE_HANDLE
 * returns it, unless a layered provider answers that ioctl in place of the
 * base.  The SIO_BSP_HANDLE* ioctls then return the socket of the provider
 * just below, and SIO_BASE_HANDLE is tried again from there, down to
 * AFD_MAX_LAYERS layers.  When no provider below answers, the lowest
 * socket reached is the base.
 */
static apr_status_t get_base_socket(SOCKET s, SOCKET *base)
{
    static const DWORD below[] = {
        SIO_BSP_HANDLE_POLL, SIO_BSP_HANDLE_SELECT, SIO_BSP_HANDLE
    };
    SOCKET next;
    DWORD bytes;
    apr_size_t i;
    int err, layer;

    for (layer = 0; layer < AFD_MAX_LAYERS; layer++) {
        if (WSAIoctl(s, SIO_BASE_HANDLE, NULL, 0, base, sizeof(*base),
                     &bytes, NULL, NULL) != SOCKET_ERROR) {
            return APR_SUCCESS;
        }
        err = WSAGetLastError();
        if (err == WSAENOTSOCK) {
            return APR_FROM_OS_ERROR(err);
        }
        for (i = 0; i < sizeof(below) / sizeof(below[0]); i++) {
            if (WSAIoctl(s, below[i], NULL, 0, &next, sizeof(next), &bytes,
                         NULL, NULL) != SOCKET_ERROR
                && next != s && next != INVALID_SOCKET) {
                break;
            }
        }
        if (i == sizeof(below) / sizeof(below[0])) {
            if (!layer) {
                return APR_FROM_OS_ERROR(err);
            }
            break;
        }
        s = next;
    }
    *base = s;
    return APR_SUCCESS;
}

/* Create an AFD handle.  \Device\Afd opened under a name of ours, without
 * extended attributes, is a control channel to the driver, tied to no
 * socket.  It only issues the polls, which complete on the completion
 * port.  Its AFD_GROUP_SIZE elements are allocated with it.
 */
static apr_status_t afd_group_create(afd_set_t *set, afd_group_t **group)
{
    static const WCHAR name[] = L"\\Device\\Afd\\Apr";
    UNICODE_STRING uname;
    OBJECT_ATTRIBUTES attr;
    IO_STATUS_BLOCK iosb;
    NTSTATUS status;
    HANDLE afd;
    afd_group_t *g;
    apr_status_t rv;

    uname.Length = sizeof(name) - sizeof(name[0]);
    uname.MaximumLength = sizeof(name);
    uname.Buffer = (PWSTR)name;
    memset(&attr, 0, sizeof(attr));
    attr.Length = sizeof(attr);
    attr.ObjectName = &uname;

    status = apr_winapi_NtCreateFile(&afd, SYNCHRONIZE, &attr, &iosb, NULL,
                                     0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                     FILE_OPEN, 0, NULL, 0);
    if (!NT_SUCCESS(status)) {
        return afd_status_error(status);
    }
    if (!CreateIoCompletionPort(afd, set->iocp, 0, 0)
        || !SetFileCompletionNotificationModes(
                afd, FILE_SKIP_SET_EVENT_ON_HANDLE)) {
        rv = apr_get_os_error();
        CloseHandle(afd);
        return rv;
    }

    g = apr_pcalloc(set->pool, sizeof(*g));
    g->afd = afd;
    g->elems = apr_pcalloc(set->pool, AFD_GROUP_SIZE * sizeof(afd_elem_t));
    g->next = set->groups;
    set->groups = g;
    *group = g;
    return APR_SUCCESS;
}

/* Get a new element, with the lock held.  It is a recycled one, else the
 * next one of the last AFD handle, or of a new handle when all are used.
 */
static apr_status_t afd_elem_get(afd_set_t *set, afd_elem_t **elem)
{
    afd_elem_t *ep;

    if (!APR_RING_EMPTY(&set->free_ring, afd_elem_t, link)) {
        ep = APR_RING_FIRST(&set->free_ring);
        APR_RING_REMOVE(ep, link);
    }
    else {
        afd_group_t *g = set->groups;

        if (g->count == AFD_GROUP_SIZE) {
            apr_status_t rv = afd_group_create(set, &g);
            if (rv != APR_SUCCESS) {
                return rv;
            }
        }
        ep = &g->elems[g->count];
        APR_RING_ELEM_INIT(ep, link);
        ep->group = g;
        g->count++;
    }
    ep->state = AFD_REQ_NONE;
    ep->in_set = 0;
    ep->queued = 0;
    ep->updated = 0;
    *elem = ep;
    return APR_SUCCESS;
}

/* Recycle an element out of the set with no AFD poll outstanding, with
 * the lock held.  It keeps its AFD handle.
 */
static void afd_elem_recycle(afd_set_t *set, afd_elem_t *elem)
{
    APR_RING_INSERT_TAIL(&set->free_ring, elem, afd_elem_t, link);
}

/* Submit the AFD poll of an idle element for its current descriptor, with
 * the lock held.  The poll completes on the completion port, even when it
 * succeeds at once because the socket is ready.
 */
static apr_status_t afd_submit(afd_set_t *set, afd_elem_t *elem)
{
    ULONG events = get_afd_events(elem->pfd.reqevents);
    NTSTATUS status;

    elem->updated = 0;
    elem->info.timeout.QuadPart = APR_INT64_MAX;
    elem->info.count = 1;
    elem->info.exclusive = FALSE;
    elem->info.handles[0].handle = (HANDLE)elem->base;
    elem->info.handles[0].events = events;
    elem->info.handles[0].status = 0;
    memset(&elem->ov, 0, sizeof(elem->ov));
    elem->ov.Internal = (ULONG_PTR)STATUS_PENDING;

    status = apr_winapi_NtDeviceIoControlFile(elem->group->afd, NULL, NULL,
                                              &elem->ov,
                                              (PIO_STATUS_BLOCK)&elem->ov,
                                              IOCTL_AFD_POLL,
                                              &elem->info, sizeof(elem->info),
                                              &elem->info, sizeof(elem->info));
    if (!NT_SUCCESS(status)) {
        return afd_status_error(status);
    }
    elem->state = AFD_REQ_SUBMITTED;
    elem->submitted = events;
    set->outstanding++;
    return APR_SUCCESS;
}

/* Cancel the outstanding AFD poll of an element, with the lock held.  Its
 * completion is dequeued as usual, cancelled or, if CancelIoEx() came too
 * late, completed.
 */
static void afd_cancel(afd_elem_t *elem)
{
    if (elem->state == AFD_REQ_SUBMITTED) {
        CancelIoEx(elem->group->afd, &elem->ov);
        elem->state = AFD_REQ_CANCELLED;
    }
}

/* Queue a level-triggered element just returned, with the lock held.  The
 * next poll polls it again, once the caller has consumed its events.
 */
static void afd_queue(afd_set_t *set, afd_elem_t *elem)
{
    if (!elem->queued) {
        APR_RING_INSERT_TAIL(&set->update_ring, elem, afd_elem_t, link);
        elem->queued = 1;
    }
}

/* Take an element out of the set, with the lock held.  An idle one is
 * recycled now, else its AFD poll is cancelled and it is recycled once the
 * completion is dequeued.  Its apr_socket_t may be freed and is not read.
 */
static void afd_unset(afd_set_t *set, afd_elem_t *elem)
{
    apr_hash_set(set->elems, &elem->pfd.desc.s, sizeof(elem->pfd.desc.s),
                 NULL);
    apr_hash_set(set->socks, &elem->sock, sizeof(elem->sock), NULL);
    elem->in_set = 0;
    if (elem->queued) {
        APR_RING_REMOVE(elem, link);
        elem->queued = 0;
    }
    if (elem->state == AFD_REQ_NONE) {
        afd_elem_recycle(set, elem);
    }
    else {
        afd_cancel(elem);
    }
}

/* Complete an element whose AFD poll a poll could not submit, with the lock
 * held.  It completes as an AFD poll signalling the error, so that
 * afd_completed() handles it like the others.  The error is
 * AFD_POLL_LOCAL_CLOSE for a closed socket, else AFD_POLL_CONNECT_FAIL.
 */
static void afd_submit_failed(afd_set_t *set, afd_elem_t *elem,
                              apr_status_t rv)
{
    /* Posted as a successful AFD poll signalling the local close or the
     * connection failure (APR_POLLERR).
     */
    memset(&elem->ov, 0, sizeof(elem->ov));
    elem->info.count = 1;
    if (rv == APR_FROM_OS_ERROR(ERROR_INVALID_HANDLE)) {
        elem->info.handles[0].events = AFD_POLL_LOCAL_CLOSE;
    }
    else {
        elem->info.handles[0].events = AFD_POLL_CONNECT_FAIL;
    }
    if (!PostQueuedCompletionStatus(set->iocp, 0, 0, &elem->ov)) {
        afd_unset(set, elem);
        return;
    }
    elem->state = AFD_REQ_SUBMITTED;
    set->outstanding++;
}

/* Submit the AFD polls of the update ring, with the lock held, before
 * waiting
 */
static void afd_update(afd_set_t *set)
{
    afd_elem_t *elem;
    apr_status_t rv;

    while (!APR_RING_EMPTY(&set->update_ring, afd_elem_t, link)) {
        elem = APR_RING_FIRST(&set->update_ring);
        APR_RING_REMOVE(elem, link);
        elem->queued = 0;
        rv = afd_submit(set, elem);
        if (rv != APR_SUCCESS) {
            afd_submit_failed(set, elem, rv);
        }
    }
}

/* Handle an element whose AFD poll completed, with the lock held.  Return
 * the events to return for it, 0 for none, and dispose of it:
 * - removed meanwhile, it is recycled.
 * - its socket closed, while polled (AFD_POLL_LOCAL_CLOSE) or while idle
 *   (the next AFD poll fails with an invalid handle if its value was not
 *   reused, see afd_add()), it leaves the set.
 * - signalled one-shot, it is not polled anymore until added again.
 * - signalled level-triggered, it is polled again by the next poll, once
 *   the caller has consumed the events.
 * - nothing signalled, cancelled for other events or added again, it is
 *   polled again at once for the pollers already waiting (*resubmitted).
 * An element added again since its AFD poll was submitted (updated) is
 * polled again whatever the poll signalled.  The poll may be that of a
 * socket closed without being removed, whose value the added socket
 * reuses.  A socket really closed fails the new poll and leaves the set.
 */
static apr_int16_t afd_completed(afd_set_t *set, afd_elem_t *elem,
                                 int *resubmitted)
{
    NTSTATUS status = (NTSTATUS)elem->ov.Internal;
    apr_int16_t rtnevents = 0;
    ULONG events = 0;
    apr_status_t rv;

    set->outstanding--;
    elem->state = AFD_REQ_NONE;
    if (!elem->in_set) {
        afd_elem_recycle(set, elem);
        return 0;
    }

    if (elem->updated) {
        /* nothing signalled for the current socket */
    }
    else if (!NT_SUCCESS(status)) {
        rv = afd_status_error(status);
        if (rv == APR_FROM_OS_ERROR(ERROR_INVALID_HANDLE)) {
            events = AFD_POLL_LOCAL_CLOSE;
        }
        else if (rv != APR_FROM_OS_ERROR(ERROR_OPERATION_ABORTED)) {
            rtnevents = APR_POLLERR;
        }
        /* else cancelled, nothing signalled */
    }
    else if (elem->info.count > 0) {
        events = elem->info.handles[0].events;
    }
    if (events & AFD_POLL_LOCAL_CLOSE) {
        afd_unset(set, elem);
        return 0;
    }
    rtnevents |= get_revents(events, elem->pfd.reqevents);

    if (rtnevents) {
        if (!(elem->pfd.reqevents & APR_POLLONESHOT)) {
            afd_queue(set, elem);
        }
        return rtnevents;
    }

    rv = afd_submit(set, elem);
    if (rv != APR_SUCCESS) {
        afd_submit_failed(set, elem, rv);
    }
    *resubmitted = 1;
    return 0;
}

/* Add a descriptor to the set, with the lock held, or update it if there.
 * desc, the caller's descriptor of a pollcb or NOCOPY pollset, is then
 * returned.  An update re-arms a one-shot descriptor or changes its events,
 * cancelling the outstanding AFD poll if it doesn't poll them all.  Windows
 * reuses handle values at once, so the socket of an update may be a new
 * one with the value of a socket closed without being removed.  Its base
 * socket is looked up again when it may differ (an AFD poll outstanding,
 * maybe the closed socket's, or a layered provider), and an outstanding
 * AFD poll is marked as submitted before the update (see afd_completed()).
 * An element of another apr_socket_t with the added socket's value is that
 * of a socket closed without being removed, since two open sockets can't
 * share a value.  It leaves the set.
 */
static apr_status_t afd_add(afd_set_t *set, const apr_pollfd_t *descriptor,
                            apr_pollfd_t *desc)
{
    afd_elem_t *elem, *stale;
    SOCKET sock, base;
    apr_status_t rv;

    if (descriptor->desc_type != APR_POLL_SOCKET) {
        return APR_EBADF;
    }
    sock = descriptor->desc.s->socketdes;

    elem = apr_hash_get(set->elems, &descriptor->desc.s,
                        sizeof(descriptor->desc.s));
    if (elem && elem->sock != sock) {
        /* The apr_socket_t's socket was closed without being removed, and
         * another one created
         */
        afd_unset(set, elem);
        elem = NULL;
    }
    stale = apr_hash_get(set->socks, &sock, sizeof(sock));
    if (stale && stale != elem) {
        /* The socket of another apr_socket_t was closed without being
         * removed, and this one reuses its value
         */
        afd_unset(set, stale);
    }

    if (!elem) {
        rv = get_base_socket(sock, &base);
        if (rv != APR_SUCCESS) {
            return rv;
        }
        rv = afd_elem_get(set, &elem);
        if (rv != APR_SUCCESS) {
            return rv;
        }
        elem->pfd = *descriptor;
        elem->desc = desc;
        elem->stamp++;
        elem->sock = sock;
        elem->base = base;
        rv = afd_submit(set, elem);
        if (rv != APR_SUCCESS) {
            afd_elem_recycle(set, elem);
            return rv;
        }
        elem->in_set = 1;
        apr_hash_set(set->elems, &elem->pfd.desc.s, sizeof(elem->pfd.desc.s),
                     elem);
        apr_hash_set(set->socks, &elem->sock, sizeof(elem->sock), elem);
        return APR_SUCCESS;
    }

    elem->pfd = *descriptor;
    elem->desc = desc;
    elem->stamp++;
    base = elem->base;
    if (elem->state != AFD_REQ_NONE || base != sock) {
        rv = get_base_socket(sock, &base);
        if (rv != APR_SUCCESS) {
            afd_unset(set, elem);
            return rv;
        }
    }
    switch (elem->state) {
    case AFD_REQ_NONE:
        elem->base = base;
        if (elem->queued) {
            APR_RING_REMOVE(elem, link);
            elem->queued = 0;
        }
        rv = afd_submit(set, elem);
        if (rv != APR_SUCCESS) {
            afd_unset(set, elem);
            return rv;
        }
        break;
    case AFD_REQ_SUBMITTED:
        if (base != elem->base
            || (get_afd_events(descriptor->reqevents) & ~elem->submitted)) {
            afd_cancel(elem);
        }
        /* fall through */
    case AFD_REQ_CANCELLED:
        elem->base = base;
        elem->updated = 1;
        break;
    }
    return APR_SUCCESS;
}

/* The element of the apr_socket_t s in the set, or NULL, with the lock
 * held.  s is not read.
 */
static APR_INLINE afd_elem_t *afd_find(afd_set_t *set, const apr_socket_t *s)
{
    return apr_hash_get(set->elems, &s, sizeof(s));
}

/* Remove the socket s of a descriptor from the set, with the lock held.
 * The apr_socket_t may be closed already, apr_socket_close() setting
 * INVALID_SOCKET.  If its socket was closed without being removed and
 * another one created since the add, the new one is not in the set
 * (APR_NOTFOUND), but the closed one's element leaves it.  A socket closed
 * while polled may have left the set already, once a poller dequeued its
 * completion (APR_NOTFOUND too).
 */
static apr_status_t afd_remove(afd_set_t *set, apr_socket_t *s)
{
    afd_elem_t *elem;
    SOCKET sock;
    apr_status_t rv;

    elem = afd_find(set, s);
    if (!elem) {
        return APR_NOTFOUND;
    }
    sock = s->socketdes;
    rv = APR_SUCCESS;
    if (sock != elem->sock && sock != INVALID_SOCKET) {
        rv = APR_NOTFOUND;
    }
    afd_unset(set, elem);
    return rv;
}

/* Wait for at most max completions, for a timeout in microseconds or none
 * if negative.  *n is set to the number dequeued.
 */
static apr_status_t afd_wait(afd_set_t *set, OVERLAPPED_ENTRY *entries,
                             ULONG max, ULONG *n, apr_interval_time_t timeout)
{
    DWORD ms;

    if (timeout < 0) {
        ms = INFINITE;
    }
    else {
        /* convert microseconds to milliseconds (round up) */
        timeout = (timeout + 999) / 1000;
        ms = (timeout < INFINITE) ? (DWORD)timeout : INFINITE - 1;
    }
    *n = 0;
    if (!GetQueuedCompletionStatusEx(set->iocp, entries, max, n, ms, FALSE)) {
        apr_status_t rv = apr_get_os_error();

        *n = 0;
        if (rv == APR_FROM_OS_ERROR(WAIT_TIMEOUT)) {
            return APR_TIMEUP;
        }
        return rv;
    }
    return APR_SUCCESS;
}

/* Poll the set.  Submit the AFD polls to update, wait for at most max
 * completions in entries, and handle them.  The signalled descriptors go
 * to results, as a copy of the caller's descriptor if kept, else of the
 * element's, or else to cb's batch (the pollcb's).  *num is set to their
 * number.  The completions of cancelled polls or removed elements are only
 * handled, and if nothing else came the wait resumes for the time left, at
 * least once more without waiting for the polls submitted again.  The
 * wakeup alone returns APR_EINTR.  *woken is set when the wakeup is
 * dequeued, with or without signalled descriptors, and the caller then
 * resets it (afd_drain_wakeup()) or posts it again.
 */
static apr_status_t afd_poll(afd_set_t *set, apr_interval_time_t timeout,
                             OVERLAPPED_ENTRY *entries, ULONG max,
                             apr_pollfd_t *results, afd_cb_t *cb,
                             apr_int32_t *num, int *woken_out)
{
    apr_interval_time_t deadline = poll_deadline(timeout);
    apr_status_t rv;
    apr_int32_t j = 0;
    int woken = 0, update, resubmitted, last = 0;
    ULONG n, i;

    for (;;) {
        afd_lock(set);
        afd_update(set);
        afd_unlock(set);

        rv = afd_wait(set, entries, max, &n, timeout);
        if (rv != APR_SUCCESS) {
            break;
        }

        afd_lock(set);
        resubmitted = 0;
        for (i = 0; i < n; i++) {
            afd_elem_t *elem;
            apr_int16_t rtnevents;

            if (!entries[i].lpOverlapped) {
                /* The wakeup (posted with no OVERLAPPED) */
                woken = 1;
                continue;
            }
            elem = CONTAINING_RECORD(entries[i].lpOverlapped, afd_elem_t, ov);
            rtnevents = afd_completed(set, elem, &resubmitted);
            if (!rtnevents) {
                continue;
            }
            if (results) {
                results[j] = (elem->desc) ? *elem->desc : elem->pfd;
                results[j].rtnevents = rtnevents;
            }
            else {
                cb->elems[j] = elem;
                pollcb_copy_collect(&cb->copy, elem->stamp, j, rtnevents);
            }
            j++;
        }
        update = resubmitted
                 || !APR_RING_EMPTY(&set->update_ring, afd_elem_t, link);
        afd_unlock(set);

        if (j || woken) {
            break;
        }
        if (timeout >= 0) {
            timeout = poll_timeout_left(timeout, deadline);
            if (timeout == 0) {
                /* Time's up, but the descriptors polled again after a
                 * cancel for other events get one more look, not waited
                 * for
                 */
                if (last || !update) {
                    rv = APR_TIMEUP;
                    break;
                }
                timeout = 0;
                last = 1;
            }
        }
    }

    *num = j;
    *woken_out = woken;
    if (j) {
        return APR_SUCCESS;
    }
    if (woken) {
        return APR_EINTR;
    }
    return rv;
}

/* Wake up the threads polling a WAKEABLE set by posting a completion with
 * no OVERLAPPED, once until a poll dequeues it
 */
static apr_status_t afd_wakeup(afd_set_t *set)
{
    if (apr_atomic_cas32(set->wakeup_set, 1, 0) == 0
        && !PostQueuedCompletionStatus(set->iocp, 0, 0, NULL)) {
        apr_status_t rv = apr_get_os_error();

        apr_atomic_set32(set->wakeup_set, 0);
        return rv;
    }
    return APR_SUCCESS;
}

/* Reset the wakeup dequeued by a poll, which returns it */
static APR_INLINE void afd_drain_wakeup(afd_set_t *set)
{
    apr_atomic_set32(set->wakeup_set, 0);
}

/* Post again the wakeup dequeued by a poll that doesn't return it (a
 * callback's error), for the next poll
 */
static void afd_repost_wakeup(afd_set_t *set)
{
    if (!PostQueuedCompletionStatus(set->iocp, 0, 0, NULL)) {
        apr_atomic_set32(set->wakeup_set, 0);
    }
}

/* Cancel the polls pending on the AFD handles and close them, then dequeue
 * all their completions and close the port.  There is no timeout, since the
 * elements are the pool's and the driver must not write to them once the
 * pool is freed.
 */
static void afd_cleanup(afd_set_t *set)
{
    OVERLAPPED_ENTRY entries[AFD_CLEANUP_ENTRIES];
    afd_group_t *g;
    ULONG n, i;

    for (g = set->groups; g; g = g->next) {
        /* Closing the handle alone completes them only if the driver does */
        CancelIoEx(g->afd, NULL);
        CloseHandle(g->afd);
    }
    while (set->outstanding) {
        if (!GetQueuedCompletionStatusEx(set->iocp, entries,
                                         AFD_CLEANUP_ENTRIES, &n,
                                         INFINITE, FALSE)) {
            break;
        }
        for (i = 0; i < n; i++) {
            if (entries[i].lpOverlapped) {
                set->outstanding--;
            }
        }
    }
    CloseHandle(set->iocp);
}

static apr_status_t afd_create(afd_set_t **ret_set, apr_uint32_t size,
                               apr_pool_t *p, apr_uint32_t flags,
                               volatile apr_uint32_t *wakeup_set)
{
    afd_set_t *set;
    afd_group_t *g;
    apr_status_t rv;

    if (!APR_HAVE_LATE_DLL_FUNC(NtCreateFile)
        || !APR_HAVE_LATE_DLL_FUNC(NtDeviceIoControlFile)
        || !APR_HAVE_LATE_DLL_FUNC(RtlNtStatusToDosError)) {
        return APR_ENOTIMPL;
    }
#if !APR_HAS_THREADS
    if (flags & APR_POLLSET_THREADSAFE) {
        return APR_ENOTIMPL;
    }
#endif

    set = apr_pcalloc(p, sizeof(*set));
    set->pool = p;
    set->wakeup_set = wakeup_set;
    set->elems = apr_hash_make(p);
    set->socks = apr_hash_make(p);
    APR_RING_INIT(&set->update_ring, afd_elem_t, link);
    APR_RING_INIT(&set->free_ring, afd_elem_t, link);
    set->nentries = size;
    set->entries = apr_palloc(p, size * sizeof(OVERLAPPED_ENTRY));

    set->iocp = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 0);
    if (!set->iocp) {
        return apr_get_os_error();
    }
    /* The first AFD handle fails if AFD is not usable here.  It fails with
     * APR_ENOTIMPL where the device is missing or denied, so that a
     * fallback can move on to the default method.
     */
    rv = afd_group_create(set, &g);
    if (rv != APR_SUCCESS) {
        CloseHandle(set->iocp);
        if (rv == APR_FROM_OS_ERROR(ERROR_FILE_NOT_FOUND)
            || rv == APR_FROM_OS_ERROR(ERROR_PATH_NOT_FOUND)
            || rv == APR_FROM_OS_ERROR(ERROR_ACCESS_DENIED)) {
            return APR_ENOTIMPL;
        }
        return rv;
    }
#if APR_HAS_THREADS
    if (flags & APR_POLLSET_THREADSAFE) {
        rv = apr_thread_mutex_create(&set->lock, APR_THREAD_MUTEX_DEFAULT, p);
        if (rv != APR_SUCCESS) {
            afd_cleanup(set);
            return rv;
        }
    }
#endif

    *ret_set = set;
    return APR_SUCCESS;
}

struct apr_pollset_private_t
{
    afd_set_t *set;
    apr_pollfd_t *result_set;
};

static apr_status_t impl_pollset_create(apr_pollset_t *pollset,
                                        apr_uint32_t size,
                                        apr_pool_t *p,
                                        apr_uint32_t flags)
{
    afd_set_t *set;
    apr_status_t rv;

    rv = afd_create(&set, size, p, flags,
                    (flags & APR_POLLSET_WAKEABLE) ? &pollset->wakeup_set
                                                   : NULL);
    if (rv != APR_SUCCESS) {
        pollset->p = NULL;
        return rv;
    }
    pollset->p = apr_pcalloc(p, sizeof(apr_pollset_private_t));
    pollset->p->set = set;
    pollset->p->result_set = apr_palloc(p, size * sizeof(apr_pollfd_t));
    return APR_SUCCESS;
}

static apr_status_t impl_pollset_cleanup(apr_pollset_t *pollset)
{
    afd_cleanup(pollset->p->set);
    return APR_SUCCESS;
}

static apr_status_t impl_pollset_add(apr_pollset_t *pollset,
                                     const apr_pollfd_t *descriptor)
{
    afd_set_t *set = pollset->p->set;
    apr_pollfd_t *desc = NULL;
    apr_status_t rv;

    if (pollset->flags & APR_POLLSET_NOCOPY) {
        desc = (apr_pollfd_t *)descriptor;
    }
    afd_lock(set);
    rv = afd_add(set, descriptor, desc);
    afd_unlock(set);
    return rv;
}

static apr_status_t impl_pollset_remove(apr_pollset_t *pollset,
                                        const apr_pollfd_t *descriptor)
{
    afd_set_t *set = pollset->p->set;
    apr_status_t rv;

    if (descriptor->desc_type != APR_POLL_SOCKET) {
        return APR_NOTFOUND;
    }
    afd_lock(set);
    rv = afd_remove(set, descriptor->desc.s);
    afd_unlock(set);
    return rv;
}

static apr_status_t impl_pollset_poll(apr_pollset_t *pollset,
                                      apr_interval_time_t timeout,
                                      apr_int32_t *num,
                                      const apr_pollfd_t **descriptors)
{
    afd_set_t *set = pollset->p->set;
    apr_status_t rv;
    int woken;

    rv = afd_poll(set, timeout, set->entries, set->nentries,
                  pollset->p->result_set, NULL, num, &woken);
    if (woken) {
        afd_drain_wakeup(set);
    }
    if (*num && descriptors) {
        *descriptors = pollset->p->result_set;
    }
    return rv;
}

/* A poller keeps its completion entries and results in its own arrays */
static apr_status_t impl_pollset_poller_create(apr_pollset_poller_t *poller,
                                               apr_pool_t *p)
{
    poller->buf = apr_palloc(p, poller->max * sizeof(OVERLAPPED_ENTRY));
    return APR_SUCCESS;
}

static apr_status_t impl_pollset_poller_poll(apr_pollset_poller_t *poller,
                                             apr_interval_time_t timeout,
                                             apr_int32_t *num)
{
    afd_set_t *set = poller->pollset->p->set;
    apr_status_t rv;
    int woken;

    rv = afd_poll(set, timeout, poller->buf, poller->max, poller->results,
                  NULL, num, &woken);
    if (woken) {
        afd_drain_wakeup(set);
    }
    return rv;
}

static apr_status_t impl_pollset_wakeup(apr_pollset_t *pollset)
{
    return afd_wakeup(pollset->p->set);
}

/* The reqevents honored (apr_poll_method_options()) */
#define AFD_OPTIONS (APR_POLLIN | APR_POLLPRI | APR_POLLOUT \
                     | APR_POLLONESHOT | APR_POLLRDHUP)

static const apr_pollset_provider_t impl = {
    impl_pollset_create,
    impl_pollset_add,
    impl_pollset_remove,
    impl_pollset_poll,
    impl_pollset_wakeup,
    impl_pollset_poller_create,
    impl_pollset_poller_poll,
    impl_pollset_cleanup,
    "afd",
    APR_POLLSET_AFD,
    AFD_OPTIONS
};

const apr_pollset_provider_t *apr_pollset_provider_afd = &impl;

/* The element of the result res of cb's batch, with the lock held, if it
 * is still in the set with the stamp of that add.  NULL if it was removed
 * or added again since.
 */
static afd_elem_t *afd_cb_find(afd_cb_t *cb, const pollcb_copy_result_t *res)
{
    afd_elem_t *elem = cb->elems[res->k];

    return (elem->in_set && elem->stamp == res->arm_seq) ? elem : NULL;
}

/* After a callback's error, re-arm the APR_POLLONESHOT descriptor of the
 * result res not called back, if the set still holds its add.  Disarmed by
 * this report, it would never be reported again.  The level-triggered ones
 * are polled again by the next poll already.
 */
static void afd_cb_rearm(afd_cb_t *cb, const pollcb_copy_result_t *res)
{
    afd_elem_t *elem = afd_cb_find(cb, res);

    if (elem && (elem->pfd.reqevents & APR_POLLONESHOT)) {
        afd_queue(cb->set, elem);
    }
}

static apr_status_t impl_pollcb_create(apr_pollcb_t *pollcb,
                                       apr_uint32_t size,
                                       apr_pool_t *p,
                                       apr_uint32_t flags)
{
    apr_uint32_t set_flags = 0;
    afd_cb_t *cb;
    apr_status_t rv;

#if APR_HAS_THREADS
    /* Always locked, since adds and removes may come from any thread */
    set_flags = APR_POLLSET_THREADSAFE;
#endif
    cb = apr_pcalloc(p, sizeof(*cb));
    /* Room for the wakeup's completion besides size descriptors, so that
     * the wakeup doesn't cut a batch of size
     */
    rv = afd_create(&cb->set, size + 1, p, set_flags,
                    (flags & APR_POLLSET_WAKEABLE) ? &pollcb->wakeup_set
                                                   : NULL);
    if (rv != APR_SUCCESS) {
        return rv;
    }
    rv = pollcb_copy_init(&cb->copy, size + 1, p);
    if (rv != APR_SUCCESS) {
        afd_cleanup(cb->set);
        return rv;
    }
    cb->elems = apr_palloc(p, (size + 1) * sizeof(afd_elem_t *));
    pollcb->pollset.afd = cb;
    return APR_SUCCESS;
}

static apr_status_t impl_pollcb_cleanup(apr_pollcb_t *pollcb)
{
    afd_cleanup(pollcb->pollset.afd->set);
    return APR_SUCCESS;
}

static apr_status_t impl_pollcb_add(apr_pollcb_t *pollcb,
                                    apr_pollfd_t *descriptor)
{
    afd_cb_t *cb = pollcb->pollset.afd;
    apr_status_t rv;

    afd_lock(cb->set);
    rv = afd_add(cb->set, descriptor, descriptor);
    if (rv == APR_SUCCESS) {
        pollcb_copy_adding(&cb->copy, descriptor->desc.s);
    }
    afd_unlock(cb->set);
    return rv;
}

static apr_status_t impl_pollcb_remove(apr_pollcb_t *pollcb,
                                       apr_pollfd_t *descriptor)
{
    afd_cb_t *cb = pollcb->pollset.afd;
    apr_socket_t *s;
    apr_status_t rv;

    if (descriptor->desc_type != APR_POLL_SOCKET) {
        return APR_NOTFOUND;
    }
    /* Read once, since the descriptor may change once its callback returns */
    s = descriptor->desc.s;

    afd_lock(cb->set);
    rv = afd_remove(cb->set, s);
    pollcb_copy_wait_called(&cb->copy, s, cb->set->lock);
    afd_unlock(cb->set);
    return rv;
}

static apr_status_t impl_pollcb_poll(apr_pollcb_t *pollcb,
                                     apr_interval_time_t timeout,
                                     apr_pollcb_cb_t func,
                                     void *baton)
{
    afd_cb_t *cb = pollcb->pollset.afd;
    afd_set_t *set = cb->set;
    apr_status_t rv;
    apr_int32_t num;
    apr_uint32_t i;
    int woken;

    /* Not from a callback, which would overwrite the batch being called
     * back
     */
    if (cb->copy.in_callbacks) {
        return APR_EINVAL;
    }

    cb->copy.nresults = 0;
    rv = afd_poll(set, timeout, set->entries, set->nentries, NULL, cb, &num,
                  &woken);
    if (!num) {
        /* APR_EINTR for the wakeup alone */
        if (woken) {
            afd_drain_wakeup(set);
        }
        return rv;
    }

    cb->copy.in_callbacks = 1;
    afd_lock(set);

    for (i = 0; i < cb->copy.nresults; i++) {
        const pollcb_copy_result_t *res = &cb->copy.results[i];
        const apr_socket_t *s;
        apr_pollfd_t *pollfd;
        afd_elem_t *elem;

        if (!(elem = afd_cb_find(cb, res))) {
            continue; /* removed or added again since */
        }
        pollfd = elem->desc;
        pollfd->rtnevents = res->rtnevents;
        pollcb_copy_calling(&cb->copy, elem->pfd.desc.s);

        afd_unlock(set);
        rv = func(baton, pollfd);
        afd_lock(set);

        if ((s = pollcb_copy_called(&cb->copy)) != NULL
            && (elem = afd_find(set, s)) != NULL) {
            afd_unset(set, elem);
        }
        if (rv != APR_SUCCESS) {
            /* The rest of the batch is for the next call */
            while (++i < cb->copy.nresults) {
                afd_cb_rearm(cb, &cb->copy.results[i]);
            }
            break;
        }
    }

    afd_unlock(set);
    cb->copy.in_callbacks = 0;

    /* APR_EINTR after the batch, unless a callback failed and the wakeup
     * is for the next call
     */
    if (woken) {
        if (rv != APR_SUCCESS) {
            afd_repost_wakeup(set);
            return rv;
        }
        afd_drain_wakeup(set);
        return APR_EINTR;
    }
    return rv;
}

static apr_status_t impl_pollcb_wakeup(apr_pollcb_t *pollcb)
{
    return afd_wakeup(pollcb->pollset.afd->set);
}

static const apr_pollcb_provider_t impl_cb = {
    impl_pollcb_create,
    impl_pollcb_add,
    impl_pollcb_remove,
    impl_pollcb_poll,
    impl_pollcb_wakeup,
    impl_pollcb_cleanup,
    "afd",
    APR_POLLSET_AFD,
    AFD_OPTIONS
};

const apr_pollcb_provider_t *apr_pollcb_provider_afd = &impl_cb;

#endif /* WIN32 */
