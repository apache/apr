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

#ifndef APR_POLL_H
#define APR_POLL_H
/**
 * @file apr_poll.h
 * @brief APR Poll interface
 */
#include "apr.h"
#include "apr_pools.h"
#include "apr_errno.h"
#include "apr_inherit.h"
#include "apr_file_io.h"
#include "apr_network_io.h"

#if APR_HAVE_NETINET_IN_H
#include <netinet/in.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif /* __cplusplus */

/**
 * @defgroup apr_poll Poll Routines
 * @ingroup APR
 * @{
 */

/**
 * @defgroup pollopts Poll options
 * @ingroup apr_poll
 * @{
 */
#define APR_POLLIN    0x001     /**< Can read without blocking */
#define APR_POLLPRI   0x002     /**< Priority data available (e.g. TCP
                                 *   out-of-band data) */
#define APR_POLLOUT   0x004     /**< Can write without blocking */
#define APR_POLLERR   0x010     /**< Pending error */
#define APR_POLLHUP   0x020     /**< Hangup occurred */
#define APR_POLLNVAL  0x040     /**< Descriptor invalid */
#define APR_POLLEXCL  0x080     /**< Exclusive wake up
                                 *   @since New in 1.8.0. */
#define APR_POLLONESHOT 0x100   /**< Disarmed once returned, re-armed by
                                 *   the next add (see apr_pollset_add())
                                 *   @since New in 1.8.0. */
#define APR_POLLET    0x200     /**< Edge-triggered: returned when a
                                 *   condition becomes true, not while it
                                 *   stays so (see apr_pollset_add())
                                 *   @since New in 1.8.0. */
#define APR_POLLRDHUP 0x400     /**< Peer's half-close, requested with and
                                 *   returned with APR_POLLIN (see
                                 *   apr_pollset_add())
                                 *   @since New in 1.8.0. */
/** @} */

/**
 * @defgroup pollflags Pollset Flags
 * @ingroup apr_poll
 * @{
 */
#define APR_POLLSET_THREADSAFE 0x001 /**< Adding or removing a descriptor is
                                      * thread-safe
                                      */
#define APR_POLLSET_NOCOPY     0x002 /**< Descriptors passed to apr_pollset_add()
                                      * need not be copied (see
                                      * apr_pollset_add())
                                      */
#define APR_POLLSET_WAKEABLE   0x004 /**< Poll operations are interruptable by
                                      * apr_pollset_wakeup() or apr_pollcb_wakeup()
                                      */
#define APR_POLLSET_NODEFAULT  0x010 /**< Do not try to use the default method if
                                      * the specified non-default method cannot be
                                      * used
                                      */
/** @} */

/**
 * Pollset Methods
 */
typedef enum {
    APR_POLLSET_DEFAULT,        /**< Platform default poll method */
    APR_POLLSET_SELECT,         /**< Poll uses select method */
    APR_POLLSET_KQUEUE,         /**< Poll uses kqueue method */
    APR_POLLSET_PORT,           /**< Poll uses Solaris event port method */
    APR_POLLSET_EPOLL,          /**< Poll uses epoll method */
    APR_POLLSET_POLL,           /**< Poll uses poll method */
    APR_POLLSET_AIO_MSGQ,       /**< Poll uses z/OS asio method */
    APR_POLLSET_AFD             /**< Poll uses Windows' AFD method (sockets only)
                                 *   @since New in 1.8.0. */
} apr_pollset_method_e;

/** Poll method (an alias of apr_pollset_method_e, for the methods of
 * apr_pollset, apr_pollcb and apr_poll())
 * @since New in 1.8.0. */
typedef apr_pollset_method_e apr_poll_method_e;

/** Used in apr_pollfd_t to determine what the apr_descriptor is */
typedef enum {
    APR_NO_DESC,                /**< nothing here */
    APR_POLL_SOCKET,            /**< descriptor refers to a socket */
    APR_POLL_FILE,              /**< descriptor refers to a file */
    APR_POLL_LASTDESC           /**< @deprecated descriptor is the last one in the list */
} apr_datatype_e ;

/** Union of either an APR file or socket. */
typedef union {
    apr_file_t *f;              /**< file */
    apr_socket_t *s;            /**< socket */
} apr_descriptor;

/** @see apr_pollfd_t */
typedef struct apr_pollfd_t apr_pollfd_t;

/** Poll descriptor set. */
struct apr_pollfd_t {
    apr_pool_t *p;              /**< associated pool */
    apr_datatype_e desc_type;   /**< descriptor type */
    apr_int16_t reqevents;      /**< requested events */
    apr_int16_t rtnevents;      /**< returned events */
    apr_descriptor desc;        /**< @see apr_descriptor */
    void *client_data;          /**< allows app to associate context */
};


/* General-purpose poll API for arbitrarily large numbers of
 * file descriptors
 */

/** Opaque structure used for pollset API */
typedef struct apr_pollset_t apr_pollset_t;

/**
 * Set up a pollset object
 * @param pollset  The pointer in which to return the newly created object
 * @param size The maximum number of descriptors that this pollset can hold
 * @param p The pool from which to allocate the pollset
 * @param flags Optional flags to modify the operation of the pollset.
 *
 * @remark If flags contains APR_POLLSET_THREADSAFE, then a pollset is
 *         created on which it is safe to make concurrent calls to
 *         apr_pollset_add(), apr_pollset_remove() and apr_pollset_poll()
 *         from separate threads.  This feature is only supported on some
 *         platforms; the apr_pollset_create() call will fail with
 *         APR_ENOTIMPL on platforms where it is not supported.
 * @remark If flags contains APR_POLLSET_WAKEABLE, then a pollset is
 *         created with an additional internal pipe object used for the
 *         apr_pollset_wakeup() call. The actual size of pollset is
 *         in that case @a size + 1. This feature is only supported on some
 *         platforms; the apr_pollset_create() call will fail with
 *         APR_ENOTIMPL on platforms where it is not supported.
 * @remark With the poll and select methods, an APR_POLLSET_THREADSAFE
 *         pollset has that pipe too, for an add from another thread to
 *         interrupt a running poll, so its actual size is also @a size + 1.
 *         With select, that size must not exceed FD_SETSIZE (APR_EINVAL),
 *         and on Unix the pipe must get a descriptor below FD_SETSIZE
 *         (APR_EBADF).
 * @remark If flags contains APR_POLLSET_NOCOPY, then the apr_pollfd_t
 *         structures passed to apr_pollset_add() are not copied and
 *         must have a lifetime at least as long as the pollset.
 * @remark Some poll methods (including APR_POLLSET_KQUEUE,
 *         APR_POLLSET_PORT, and APR_POLLSET_EPOLL) do not have a
 *         fixed limit on the size of the pollset. For these methods,
 *         the size parameter controls the maximum number of
 *         descriptors that will be returned by a single call to
 *         apr_pollset_poll().
 */
APR_DECLARE(apr_status_t) apr_pollset_create(apr_pollset_t **pollset,
                                             apr_uint32_t size,
                                             apr_pool_t *p,
                                             apr_uint32_t flags);

/**
 * Set up a pollset object
 * @param pollset  The pointer in which to return the newly created object
 * @param size The maximum number of descriptors that this pollset can hold
 * @param p The pool from which to allocate the pollset
 * @param flags Optional flags to modify the operation of the pollset.
 * @param method Poll method to use. See #apr_pollset_method_e.  If this
 *         method cannot be used, the default method will be used unless the
 *         APR_POLLSET_NODEFAULT flag has been specified.  If the default
 *         method is not implemented at run time (APR_ENOTIMPL), the poll
 *         method is used where available, unless an explicit method was
 *         asked with APR_POLLSET_NODEFAULT.
 *
 * @remark If flags contains APR_POLLSET_THREADSAFE, then a pollset is
 *         created on which it is safe to make concurrent calls to
 *         apr_pollset_add(), apr_pollset_remove() and apr_pollset_poll()
 *         from separate threads.  This feature is only supported on some
 *         platforms; the apr_pollset_create_ex() call will fail with
 *         APR_ENOTIMPL on platforms where it is not supported.
 * @remark If flags contains APR_POLLSET_WAKEABLE, then a pollset is
 *         created with additional internal pipe object used for the
 *         apr_pollset_wakeup() call. The actual size of pollset is
 *         in that case size + 1. This feature is only supported on some
 *         platforms; the apr_pollset_create_ex() call will fail with
 *         APR_ENOTIMPL on platforms where it is not supported.
 * @remark With the poll and select methods, an APR_POLLSET_THREADSAFE
 *         pollset has that pipe too, for an add from another thread to
 *         interrupt a running poll, so its actual size is also @a size + 1.
 *         With select, that size must not exceed FD_SETSIZE (APR_EINVAL),
 *         and on Unix the pipe must get a descriptor below FD_SETSIZE
 *         (APR_EBADF).
 * @remark If flags contains APR_POLLSET_NOCOPY, then the apr_pollfd_t
 *         structures passed to apr_pollset_add() are not copied and
 *         must have a lifetime at least as long as the pollset.
 * @remark Some poll methods (including APR_POLLSET_KQUEUE,
 *         APR_POLLSET_PORT, and APR_POLLSET_EPOLL) do not have a
 *         fixed limit on the size of the pollset. For these methods,
 *         the size parameter controls the maximum number of
 *         descriptors that will be returned by a single call to
 *         apr_pollset_poll().
 */
APR_DECLARE(apr_status_t) apr_pollset_create_ex(apr_pollset_t **pollset,
                                                apr_uint32_t size,
                                                apr_pool_t *p,
                                                apr_uint32_t flags,
                                                apr_pollset_method_e method);

/**
 * Destroy a pollset object
 * @param pollset The pollset to destroy
 */
APR_DECLARE(apr_status_t) apr_pollset_destroy(apr_pollset_t *pollset);

/**
 * Add a socket or file descriptor to a pollset
 * @param pollset The pollset to which to add the descriptor
 * @param descriptor The descriptor to add
 * @remark If you set client_data in the descriptor, that value
 *         will be returned in the client_data field whenever this
 *         descriptor is signalled in apr_pollset_poll().
 * @remark If the pollset has been created with APR_POLLSET_THREADSAFE
 *         and thread T1 is blocked in a call to apr_pollset_poll() for
 *         this same pollset that is being modified via apr_pollset_add()
 *         in thread T2, the currently executing apr_pollset_poll() call in
 *         T1 will either: (1) automatically include the newly added descriptor
 *         in the set of descriptors it is watching or (2) return immediately
 *         with APR_EINTR.  Option (1) is recommended, but option (2) is
 *         allowed for implementations where option (1) is impossible
 *         or impractical.
 * @remark If the pollset has been created with APR_POLLSET_NOCOPY, the
 *         apr_pollfd_t structure referenced by descriptor may not be copied
 *         and must have a lifetime at least as long as the pollset.
 * @remark Do not add the same socket or file descriptor to the same pollset
 *         multiple times, even if the requested events differ, unless it
 *         was added with APR_POLLONESHOT or APR_POLLET and is added again in
 *         the same mode, which re-arms it or changes its events, or a
 *         one-shot one is made edge-triggered (see below).  To change the
 *         events of any other descriptor, or the mode of any other
 *         descriptor (level-triggered, one-shot, edge-triggered or
 *         exclusive), first remove it with apr_pollset_remove(), then add it
 *         again specifying all requested events.
 * @remark A descriptor added with APR_POLLONESHOT is disarmed once returned
 *         by a poll but stays in the pollset until removed; adding it again
 *         one-shot re-arms it, with the events then requested.  APR_ENOTIMPL
 *         is returned where the pollset's method doesn't honor
 *         APR_POLLONESHOT (see apr_poll_method_options()).
 *         With kqueue, APR_POLLIN and APR_POLLOUT are disarmed separately,
 *         so a descriptor polled for both may be returned once per
 *         condition.
 * @remark A descriptor added with APR_POLLET (edge-triggered) is returned
 *         when a condition becomes true (e.g. new data arrives), not while
 *         it stays so: the caller reads or writes until EAGAIN, or tracks
 *         the readiness.  Adding it again changes its events.  APR_ENOTIMPL
 *         is returned where the pollset's method doesn't honor APR_POLLET
 *         (see apr_poll_method_options()), and APR_EINVAL if APR_POLLET and
 *         APR_POLLONESHOT are both requested.  A one-shot descriptor can be
 *         made edge-triggered by adding it again.
 * @remark APR_POLLRDHUP, requested with APR_POLLIN, is returned with it
 *         once the peer has shut down its writing side, the data sent
 *         before possibly still to be read (a read then returns the end of
 *         file after them).  APR_ENOTIMPL is returned where the pollset's
 *         method doesn't honor APR_POLLRDHUP (see apr_poll_method_options()).
 * @remark APR_POLLPRI is ignored where the pollset's method doesn't honor it
 *         (see apr_poll_method_options()): kqueue, and poll on macOS, whose
 *         poll() never reports TCP out-of-band data.
 */
APR_DECLARE(apr_status_t) apr_pollset_add(apr_pollset_t *pollset,
                                          const apr_pollfd_t *descriptor);

/**
 * Remove a descriptor from a pollset
 * @param pollset The pollset from which to remove the descriptor
 * @param descriptor The descriptor to remove
 * @remark If the descriptor is not found, APR_NOTFOUND is returned.
 * @remark If the pollset has been created with APR_POLLSET_THREADSAFE
 *         and thread T1 is blocked in a call to apr_pollset_poll() for
 *         this same pollset that is being modified via apr_pollset_remove()
 *         in thread T2, the currently executing apr_pollset_poll() call in
 *         T1 will either: (1) automatically exclude the newly added descriptor
 *         in the set of descriptors it is watching or (2) return immediately
 *         with APR_EINTR.  Option (1) is recommended, but option (2) is
 *         allowed for implementations where option (1) is impossible
 *         or impractical.
 * @remark apr_pollset_remove() cannot be used to remove a subset of requested
 *         events for a descriptor.  The reqevents field in the apr_pollfd_t
 *         parameter must contain the same value when removing as when adding.
 * @remark A descriptor must be removed before its socket or file is closed,
 *         and before the pool holding them is cleared (or the one holding
 *         its apr_pollfd_t, with APR_POLLSET_NOCOPY).
 */
APR_DECLARE(apr_status_t) apr_pollset_remove(apr_pollset_t *pollset,
                                             const apr_pollfd_t *descriptor);

/**
 * Block for activity on the descriptor(s) in a pollset
 * @param pollset The pollset to use
 * @param timeout The amount of time in microseconds to wait.  This is a
 *                maximum, not a minimum.  If a descriptor is signalled, the
 *                function will return before this time.  If timeout is
 *                negative, the function will block until a descriptor is
 *                signalled or until apr_pollset_wakeup() has been called.
 * @param num Number of signalled descriptors (output parameter)
 * @param descriptors Array of signalled descriptors (output parameter)
 * @return APR_SUCCESS: *num descriptors are signalled, possibly none if the
 *         only events were for descriptors removed or disarmed meanwhile,
 *         or one-shot ones returned to another thread (poll again);
 *         APR_EINTR: woken up with no signalled descriptor (see below);
 *         APR_TIMEUP: the timeout elapsed with no signalled descriptor;
 *         or another error.
 * @remark APR_EINTR will be returned if the pollset has been created with
 *         APR_POLLSET_WAKEABLE, apr_pollset_wakeup() has been called while
 *         waiting for activity, and there were no signalled descriptors at the
 *         time of the wakeup call.
 * @remark With the poll and select methods and APR_POLLSET_THREADSAFE, an
 *         apr_pollset_add() from another thread during the call interrupts
 *         it the same way if the pollset was created with
 *         APR_POLLSET_WAKEABLE, as in option (2) of apr_pollset_add().
 *         Without it, the call polls again with the added descriptor, as in
 *         option (1).  If other descriptors are signalled, though, they are
 *         returned and the added descriptor is polled by the next call.
 * @remark Multiple signalled conditions for the same descriptor may be reported
 *         in one or more returned apr_pollfd_t structures, depending on the
 *         implementation.
 */
APR_DECLARE(apr_status_t) apr_pollset_poll(apr_pollset_t *pollset,
                                           apr_interval_time_t timeout,
                                           apr_int32_t *num,
                                           const apr_pollfd_t **descriptors);

/**
 * Return a printable representation of the pollset method.
 * @param pollset The pollset to use
 */
APR_DECLARE(const char *) apr_pollset_method_name(apr_pollset_t *pollset);

/**
 * Return the method used by a pollset: the one it was created with, or the
 * default one it resolved or fell back to (never APR_POLLSET_DEFAULT).
 * @param pollset The pollset
 * @since New in 1.8.0.
 */
APR_DECLARE(apr_poll_method_e) apr_pollset_method_get(apr_pollset_t *pollset);

/** Opaque structure used for one thread's polls of a pollset
 * @since New in 1.8.0. */
typedef struct apr_pollset_poller_t apr_pollset_poller_t;

/**
 * Create a poller of a pollset, for one thread to poll the pollset while
 * others poll it too, each with its own poller.
 * @param poller The poller created (output parameter)
 * @param pollset The pollset to poll, created with APR_POLLSET_NOCOPY
 * @param max The maximum number of descriptors a poll returns (at least 1)
 * @param p The pool to allocate the poller from, used by the polling thread
 *          only (e.g. its own)
 * @return APR_SUCCESS, APR_EINVAL if max is less than 1, APR_ENOTIMPL if the
 *         pollset's method doesn't support pollers or the pollset was not
 *         created with APR_POLLSET_NOCOPY, or another error.
 * @remark The poller and its results stay valid as long as both the pollset
 *         and p.
 * @remark Several threads polling the pollset concurrently, each with its
 *         own poller, need an APR_POLLSET_THREADSAFE pollset; without it,
 *         one poller at a time.
 * @since New in 1.8.0.
 */
APR_DECLARE(apr_status_t) apr_pollset_poller_create(apr_pollset_poller_t **poller,
                                                    apr_pollset_t *pollset,
                                                    apr_int32_t max,
                                                    apr_pool_t *p);

/**
 * Block for activity on the descriptor(s) in a poller's pollset, as with
 * apr_pollset_poll(), the signalled descriptors returned in the poller's
 * array (at most its max).
 * @param poller The poller to use
 * @param timeout The amount of time in microseconds to wait, as for
 *                apr_pollset_poll()
 * @param num Number of signalled descriptors (output parameter)
 * @param descriptors Array of signalled descriptors (output parameter)
 * @return As apr_pollset_poll().
 * @remark Each signalled APR_POLLONESHOT descriptor is returned to a single
 *         poller.  apr_pollset_wakeup() interrupts at least one polling
 *         thread, possibly several (epoll, kqueue, port): callers check what
 *         the wakeup signals after any return.
 * @remark Polling from several threads concurrently, or adding or removing
 *         descriptors while polling, needs an APR_POLLSET_THREADSAFE
 *         pollset; with the poll and select methods, a descriptor added
 *         during the call is polled as with apr_pollset_poll().
 * @since New in 1.8.0.
 */
APR_DECLARE(apr_status_t) apr_pollset_poller_poll(apr_pollset_poller_t *poller,
                                                  apr_interval_time_t timeout,
                                                  apr_int32_t *num,
                                                  const apr_pollfd_t **descriptors);

/**
 * Interrupt a blocked apr_pollset_poll() or apr_pollset_poller_poll() call:
 * at least one of the threads polling the pollset, possibly several.
 * @param pollset The pollset to use
 * @remark If the pollset was not created with APR_POLLSET_WAKEABLE the
 *         return value is APR_EINIT.
 */
APR_DECLARE(apr_status_t) apr_pollset_wakeup(apr_pollset_t *pollset);

/**
 * Poll the descriptors in the poll structure
 * @param aprset The poll structure we will be using.
 * @param numsock The number of descriptors we are polling
 * @param nsds The number of descriptors signalled (output parameter)
 * @param timeout The amount of time in microseconds to wait.  This is a
 *                maximum, not a minimum.  If a descriptor is signalled, the
 *                function will return before this time.  If timeout is
 *                negative, the function will block until a descriptor is
 *                signalled.
 * @remark The number of descriptors signalled is returned in the third argument.
 *         This is a blocking call, and it will not return until either a
 *         descriptor has been signalled or the timeout has expired.
 * @remark The rtnevents field in the apr_pollfd_t array will only be filled-
 *         in if the return value is APR_SUCCESS.
 * @remark APR_POLLPRI is not returned for TCP out-of-band data on macOS,
 *         whose poll() never reports it.
 */
APR_DECLARE(apr_status_t) apr_poll(apr_pollfd_t *aprset, apr_int32_t numsock,
                                   apr_int32_t *nsds,
                                   apr_interval_time_t timeout);

/**
 * Return a printable representation of the default pollset method
 * (APR_POLLSET_DEFAULT).
 */
APR_DECLARE(const char *) apr_poll_method_defname(void);

/**
 * Return the method used by apr_poll(): APR_POLLSET_POLL or
 * APR_POLLSET_SELECT.
 * @since New in 1.8.0.
 */
APR_DECLARE(apr_poll_method_e) apr_poll_method_get(void);

/**
 * Return the default method of apr_pollset and apr_pollcb (what
 * APR_POLLSET_DEFAULT resolves to).
 * @since New in 1.8.0.
 */
APR_DECLARE(apr_poll_method_e) apr_poll_method_default(void);

/**
 * Return a printable representation of a method, available or not on this
 * platform (APR_POLLSET_DEFAULT: the default method's).
 * @param method The method
 * @remark apr_poll_method_defname() is
 *         apr_poll_method_name(apr_poll_method_default()).
 * @since New in 1.8.0.
 */
APR_DECLARE(const char *) apr_poll_method_name(apr_poll_method_e method);

/**
 * Return the requested events (reqevents) that a method honors, for both
 * its pollsets and pollcbs (APR_POLLSET_DEFAULT: the default method's), or
 * zero if the method is not available on this platform.
 * @param method The method
 * @remark apr_pollset_add() and apr_pollcb_add() fail with APR_ENOTIMPL
 *         for APR_POLLONESHOT, APR_POLLET or APR_POLLRDHUP not honored by
 *         their method; the other events not honored (e.g. APR_POLLPRI,
 *         APR_POLLEXCL) are ignored, as by apr_poll().
 * @remark For apr_poll(), use apr_poll_method_options(apr_poll_method_get()),
 *         APR_POLLONESHOT and APR_POLLET not applying.
 * @since New in 1.8.0.
 */
APR_DECLARE(apr_int16_t) apr_poll_method_options(apr_poll_method_e method);

/** Opaque structure used for pollcb API */
typedef struct apr_pollcb_t apr_pollcb_t;

/**
 * Set up a pollcb object
 * @param pollcb  The pointer in which to return the newly created object
 * @param size The maximum number of descriptors that a single _poll can return.
 * @param p The pool from which to allocate the pollcb
 * @param flags Optional flags to modify the operation of the pollcb.
 *
 * @remark If flags contains APR_POLLSET_WAKEABLE, then a pollcb is
 *         created with an additional internal pipe object used for the
 *         apr_pollcb_wakeup() call. The actual size of pollcb is
 *         in that case @a size + 1.
 * @remark With the poll and select methods and threads, a pollcb has that
 *         pipe even without APR_POLLSET_WAKEABLE, for an add from another
 *         thread to interrupt a running poll, so its actual size is
 *         @a size + 1.  With select, that size must not exceed FD_SETSIZE
 *         (APR_EINVAL), and on Unix the pipe must get a descriptor below
 *         FD_SETSIZE (APR_EBADF).
 * @remark Pollcb is only supported on some platforms; the apr_pollcb_create()
 *         call will fail with APR_ENOTIMPL on platforms where it is not supported.
 * @remark apr_pollcb_add() and apr_pollcb_remove() may be called from any
 *         thread, also during apr_pollcb_poll(), except on OS/2.
 *         APR_POLLSET_THREADSAFE is implied.  apr_pollcb_poll() is called by
 *         one thread at a time.
 */
APR_DECLARE(apr_status_t) apr_pollcb_create(apr_pollcb_t **pollcb,
                                            apr_uint32_t size,
                                            apr_pool_t *p,
                                            apr_uint32_t flags);

/**
 * Set up a pollcb object
 * @param pollcb  The pointer in which to return the newly created object
 * @param size The maximum number of descriptors that a single _poll can return.
 * @param p The pool from which to allocate the pollcb
 * @param flags Optional flags to modify the operation of the pollcb.
 * @param method Poll method to use. See #apr_pollset_method_e.  If this
 *         method cannot be used, the default method will be used unless the
 *         APR_POLLSET_NODEFAULT flag has been specified.
 *
 * @remark If flags contains APR_POLLSET_WAKEABLE, then a pollcb is
 *         created with an additional internal pipe object used for the
 *         apr_pollcb_wakeup() call. The actual size of pollcb is
 *         in that case @a size + 1.
 * @remark With the poll and select methods and threads, a pollcb has that
 *         pipe even without APR_POLLSET_WAKEABLE, for an add from another
 *         thread to interrupt a running poll, so its actual size is
 *         @a size + 1.  With select, that size must not exceed FD_SETSIZE
 *         (APR_EINVAL), and on Unix the pipe must get a descriptor below
 *         FD_SETSIZE (APR_EBADF).
 * @remark Pollcb is only supported on some platforms; the apr_pollcb_create_ex()
 *         call will fail with APR_ENOTIMPL on platforms where it is not supported.
 * @remark See apr_pollcb_create() for the threads.
 */
APR_DECLARE(apr_status_t) apr_pollcb_create_ex(apr_pollcb_t **pollcb,
                                               apr_uint32_t size,
                                               apr_pool_t *p,
                                               apr_uint32_t flags,
                                               apr_pollset_method_e method);

/**
 * Add a socket or file descriptor to a pollcb
 * @param pollcb The pollcb to which to add the descriptor
 * @param descriptor The descriptor to add
 * @remark If you set client_data in the descriptor, that value will be
 *         returned in the client_data field whenever this descriptor is
 *         signalled in apr_pollcb_poll().
 * @remark Unlike the apr_pollset API, the descriptor is not copied, and users
 *         must retain the memory used by descriptor, as the same pointer will
 *         be returned to them from apr_pollcb_poll.
 * @remark Do not add the same socket or file descriptor to the same pollcb
 *         multiple times, even if the requested events differ, unless it
 *         was added with APR_POLLONESHOT or APR_POLLET and is added again in
 *         the same mode, which re-arms it or changes its events, or a
 *         one-shot one is made edge-triggered (see below).  To change the
 *         events of any other descriptor, or the mode of any other
 *         descriptor, first remove it with apr_pollcb_remove(), then add it
 *         again specifying all requested events.
 * @remark An APR_POLLONESHOT descriptor is disarmed once returned by
 *         apr_pollcb_poll() but stays in the pollcb: adding it again
 *         one-shot re-arms it, and
 *         apr_pollcb_remove() removes it whether armed or not (APR_NOTFOUND
 *         may be returned for a disarmed one, depending on the method).
 * @remark APR_POLLET applies as for apr_pollset_add(): adding an
 *         edge-triggered descriptor again changes its events.
 */
APR_DECLARE(apr_status_t) apr_pollcb_add(apr_pollcb_t *pollcb,
                                         apr_pollfd_t *descriptor);
/**
 * Remove a descriptor from a pollcb
 * @param pollcb The pollcb from which to remove the descriptor
 * @param descriptor The descriptor to remove
 * @remark If the descriptor is not found, APR_NOTFOUND is returned.
 * @remark apr_pollcb_remove() cannot be used to remove a subset of requested
 *         events for a descriptor.  The reqevents field in the apr_pollfd_t
 *         parameter must contain the same value when removing as when adding.
 * @remark Once apr_pollcb_remove() has returned, the descriptor is not passed
 *         to the callback anymore, unless added again.  Called from another
 *         thread while the descriptor's callback runs, it waits for that
 *         callback.  So the callback must not wait for the caller then, for
 *         a lock it holds, its thread's end or work it does.
 * @remark A descriptor must be removed before its socket or file is closed,
 *         or the pool holding them or its apr_pollfd_t is cleared.
 * @remark If the descriptor's running callback removed it, APR_NOTFOUND is
 *         returned, and the descriptor is removed again if that callback
 *         adds it back.
 */
APR_DECLARE(apr_status_t) apr_pollcb_remove(apr_pollcb_t *pollcb,
                                            apr_pollfd_t *descriptor);

/**
 * Function prototype for pollcb handlers
 * @param baton Opaque baton passed into apr_pollcb_poll()
 * @param descriptor Contains the notification for an active descriptor.
 *                   The @a rtnevents member describes which events were triggered
 *                   for this descriptor.
 * @remark If the pollcb handler does not return APR_SUCCESS, the apr_pollcb_poll()
 *         call returns with the handler's return value.
 * @remark The callback may add or remove descriptors.  To hand its
 *         descriptor to another thread, the descriptor must have been added
 *         with APR_POLLONESHOT or be removed by the callback, and that
 *         thread adds it again when done.  Otherwise it may be reported
 *         again.  With kqueue, APR_POLLIN and APR_POLLOUT are reported and
 *         disarmed separately (see apr_pollset_add()), so a one-shot
 *         descriptor polled for both is handed off by removing it.
 */
typedef apr_status_t (*apr_pollcb_cb_t)(void *baton, apr_pollfd_t *descriptor);

/**
 * Block for activity on the descriptor(s) in a pollcb
 * @param pollcb The pollcb to use
 * @param timeout The amount of time in microseconds to wait.  This is a
 *                maximum, not a minimum.  If a descriptor is signalled, the
 *                function will return before this time.  If timeout is
 *                negative, the function will block until a descriptor is
 *                signalled or until apr_pollcb_wakeup() has been called.
 * @param func Callback function to call for each active descriptor.
 * @param baton Opaque baton passed to the callback function.
 * @remark Multiple signalled conditions for the same descriptor may be reported
 *         in one or more calls to the callback function, depending on the
 *         implementation.
 * @remark APR_EINTR will be returned if the pollset has been created with
 *         APR_POLLSET_WAKEABLE and apr_pollcb_wakeup() has been called while
 *         waiting for activity, after calling back the descriptors signalled
 *         with it.  If a callback fails, its error is returned and the
 *         wakeup is reported by the next call.
 * @remark With the poll and select methods, which poll a copy of the
 *         descriptors, an apr_pollcb_add() from another thread during the
 *         call interrupts it the same way if the pollcb was created with
 *         APR_POLLSET_WAKEABLE, and the added descriptor is polled by the
 *         next call.  Without it, the call polls again with the added
 *         descriptor.  If other descriptors are signalled, though, they are
 *         called back and the added descriptor is polled by the next call.
 * @remark A descriptor is passed to the callback only if it is still in the
 *         pollcb as signalled.  A descriptor removed meanwhile is not, and
 *         one added again is polled from the next call.
 * @remark After a callback's error, the descriptors not called back yet are
 *         reported by the next call.
 * @remark apr_pollcb_poll() fails with APR_EINVAL if called from a callback.
 */
APR_DECLARE(apr_status_t) apr_pollcb_poll(apr_pollcb_t *pollcb,
                                          apr_interval_time_t timeout,
                                          apr_pollcb_cb_t func,
                                          void *baton);

/**
 * Interrupt the blocked apr_pollcb_poll() call.
 * @param pollcb The pollcb to use
 * @remark If the pollcb was not created with APR_POLLSET_WAKEABLE the
 *         return value is APR_EINIT.
 */
APR_DECLARE(apr_status_t) apr_pollcb_wakeup(apr_pollcb_t *pollcb);

/**
 * Return a printable representation of the pollcb method.
 * @param pollcb The pollcb to use
 */
APR_DECLARE(const char *) apr_pollcb_method_name(apr_pollcb_t *pollcb);

/**
 * Return the method used by a pollcb: the one it was created with, or the
 * default one it resolved or fell back to (never APR_POLLSET_DEFAULT).
 * @param pollcb The pollcb
 * @since New in 1.8.0.
 */
APR_DECLARE(apr_poll_method_e) apr_pollcb_method_get(apr_pollcb_t *pollcb);

/** @} */

#ifdef __cplusplus
}
#endif

#endif  /* ! APR_POLL_H */

