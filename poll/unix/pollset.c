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
#include "apr_arch_inherit.h"

/* What APR_POLLSET_DEFAULT resolves to, and what an explicit method falls
 * back to.  WSAPoll() is favored on Windows.
 */
#ifdef WIN32
static apr_pollset_method_e pollset_default_method = APR_POLLSET_POLL;
#else
static apr_pollset_method_e pollset_default_method = POLLSET_DEFAULT_METHOD;
#endif

/* Whether the pollset has the wakeup pipe or socket.  It has none with the
 * provider's own wakeup.
 */
static int pollset_has_wakeup(apr_pollset_t *pollset)
{
    return (!pollset->provider->wakeup
            && poll_has_wakeup(pollset->provider->method, pollset->flags, 0));
}

static apr_status_t pollset_cleanup(void *p)
{
    apr_pollset_t *pollset = (apr_pollset_t *) p;
    if (pollset->provider->cleanup) {
        (*pollset->provider->cleanup)(pollset);
    }
    if (pollset_has_wakeup(pollset)) {
#if WAKEUP_USES_PIPE
        apr_poll_close_wakeup_pipe(pollset->wakeup_pipe);
#else
        apr_poll_close_wakeup_socket(pollset->wakeup_socket);
#endif
    }

    return APR_SUCCESS;
}

#if defined(HAVE_KQUEUE)
extern const apr_pollset_provider_t *apr_pollset_provider_kqueue;
#endif
#if defined(HAVE_PORT_CREATE)
extern const apr_pollset_provider_t *apr_pollset_provider_port;
#endif
#if defined(HAVE_EPOLL)
extern const apr_pollset_provider_t *apr_pollset_provider_epoll;
#endif
#if defined(HAVE_AIO_MSGQ)
extern const apr_pollset_provider_t *apr_pollset_provider_aio_msgq;
#endif
#if defined(HAVE_POLL)
extern const apr_pollset_provider_t *apr_pollset_provider_poll;
#endif
#ifdef WIN32
extern const apr_pollset_provider_t *apr_pollset_provider_afd;
#endif
extern const apr_pollset_provider_t *apr_pollset_provider_select;

const apr_pollset_provider_t *apr_pollset_provider(apr_pollset_method_e method)
{
    const apr_pollset_provider_t *provider = NULL;
    switch (method) {
        case APR_POLLSET_KQUEUE:
#if defined(HAVE_KQUEUE)
            provider = apr_pollset_provider_kqueue;
#endif
        break;
        case APR_POLLSET_PORT:
#if defined(HAVE_PORT_CREATE)
            provider = apr_pollset_provider_port;
#endif
        break;
        case APR_POLLSET_EPOLL:
#if defined(HAVE_EPOLL)
            provider = apr_pollset_provider_epoll;
#endif
        break;
        case APR_POLLSET_AIO_MSGQ:
#if defined(HAVE_AIO_MSGQ)
            provider = apr_pollset_provider_aio_msgq;
#endif
        break;
        case APR_POLLSET_POLL:
#if defined(HAVE_POLL)
            provider = apr_pollset_provider_poll;
#endif
        break;
        case APR_POLLSET_SELECT:
            provider = apr_pollset_provider_select;
        break;
        case APR_POLLSET_AFD:
#ifdef WIN32
            provider = apr_pollset_provider_afd;
#endif
        break;
        case APR_POLLSET_DEFAULT:
        break;
    }
    return provider;
}

/* Create the pollset with the provider of this method, or return
 * APR_ENOTIMPL if none is built
 */
static apr_status_t pollset_provider_create(apr_pollset_t *pollset,
                                            apr_pollset_method_e method,
                                            apr_uint32_t size,
                                            apr_pool_t *p,
                                            apr_uint32_t flags)
{
    const apr_pollset_provider_t *provider = apr_pollset_provider(method);

    if (!provider) {
        return APR_ENOTIMPL;
    }
    pollset->provider = provider;
    /* Add room for the wakeup descriptor */
    pollset->nalloc = size + pollset_has_wakeup(pollset);
    return (*provider->create)(pollset, pollset->nalloc, p, flags);
}

/* Undo the provider's create when the creation fails after it, before the
 * pool cleanup is registered
 */
static apr_status_t pollset_create_failed(apr_pollset_t *pollset,
                                          apr_status_t rv)
{
    if (pollset->provider->cleanup) {
        (*pollset->provider->cleanup)(pollset);
    }
    return rv;
}

APR_DECLARE(apr_status_t) apr_pollset_create_ex(apr_pollset_t **ret_pollset,
                                                apr_uint32_t size,
                                                apr_pool_t *p,
                                                apr_uint32_t flags,
                                                apr_pollset_method_e method)
{
    apr_status_t rv;
    apr_pollset_t *pollset;
    const apr_pollset_provider_t *provider = NULL;
    int nodefault = (method != APR_POLLSET_DEFAULT
                     && (flags & APR_POLLSET_NODEFAULT));

    *ret_pollset = NULL;

    if (method == APR_POLLSET_DEFAULT)
        method = pollset_default_method;
    while (provider == NULL) {
        provider = apr_pollset_provider(method);
        if (!provider) {
            if ((flags & APR_POLLSET_NODEFAULT) == APR_POLLSET_NODEFAULT)
                return APR_ENOTIMPL;
            if (method == pollset_default_method)
                return APR_ENOTIMPL;
            method = pollset_default_method;
        }
    }

    pollset = apr_pcalloc(p, sizeof(*pollset));
    pollset->pool = p;
    pollset->flags = flags;

    rv = pollset_provider_create(pollset, method, size, p, flags);
    if (rv == APR_ENOTIMPL && !nodefault && method != pollset_default_method) {
        rv = pollset_provider_create(pollset, pollset_default_method, size,
                                     p, flags);
    }
    /* The default method may be built but refused at run time, by the
     * kernel or for these flags.  Fall back to the poll method then, unless
     * already tried or an explicit method was asked with
     * APR_POLLSET_NODEFAULT.
     */
    if (rv == APR_ENOTIMPL && !nodefault
        && method != APR_POLLSET_POLL
        && pollset_default_method != APR_POLLSET_POLL) {
        rv = pollset_provider_create(pollset, APR_POLLSET_POLL, size, p,
                                     flags);
    }
    if (rv != APR_SUCCESS) {
        return rv;
    }
    if (pollset_has_wakeup(pollset)) {
#if WAKEUP_USES_PIPE
        /* Create wakeup pipe */
        if ((rv = apr_poll_create_wakeup_pipe(pollset->pool, &pollset->wakeup_pfd,
                                              pollset->wakeup_pipe))
                != APR_SUCCESS) {
            return pollset_create_failed(pollset, rv);
        }
#else
        /* Create wakeup socket */
        if ((rv = apr_poll_create_wakeup_socket(pollset->pool, &pollset->wakeup_pfd,
                                                pollset->wakeup_socket))
            != APR_SUCCESS) {
            return pollset_create_failed(pollset, rv);
        }
#endif
        if ((rv = apr_pollset_add(pollset, &pollset->wakeup_pfd)) != APR_SUCCESS) {
            return pollset_create_failed(pollset, rv);
        }
    }
    if (pollset_has_wakeup(pollset) || pollset->provider->cleanup)
        apr_pool_cleanup_register(p, pollset, pollset_cleanup,
                                  apr_pool_cleanup_null);

    *ret_pollset = pollset;
    return APR_SUCCESS;
}

APR_DECLARE(const char *) apr_pollset_method_name(apr_pollset_t *pollset)
{
    return pollset->provider->name;
}

APR_DECLARE(const char *) apr_poll_method_defname(void)
{
    const apr_pollset_provider_t *provider = NULL;

    provider = apr_pollset_provider(apr_poll_method_default());
    if (provider)
        return provider->name;
    else
        return "unknown";
}

APR_DECLARE(apr_poll_method_e) apr_pollset_method_get(apr_pollset_t *pollset)
{
    return pollset->provider->method;
}

APR_DECLARE(apr_status_t) apr_pollset_create(apr_pollset_t **pollset,
                                             apr_uint32_t size,
                                             apr_pool_t *p,
                                             apr_uint32_t flags)
{
    apr_pollset_method_e method = APR_POLLSET_DEFAULT;
    return apr_pollset_create_ex(pollset, size, p, flags, method);
}

APR_DECLARE(apr_status_t) apr_pollset_destroy(apr_pollset_t * pollset)
{
    if (pollset_has_wakeup(pollset) || pollset->provider->cleanup)
        return apr_pool_cleanup_run(pollset->pool, pollset,
                                    pollset_cleanup);
    else
        return APR_SUCCESS;
}

APR_DECLARE(apr_status_t) apr_pollset_wakeup(apr_pollset_t *pollset)
{
    /* Not for the wakeup pipe implied by the poll and select methods */
    if (!(pollset->flags & APR_POLLSET_WAKEABLE))
        return APR_EINIT;

    if (pollset->provider->wakeup) {
        return (*pollset->provider->wakeup)(pollset);
    }
    return pollset_send_wakeup(pollset);
}

APR_DECLARE(apr_status_t) apr_pollset_add(apr_pollset_t *pollset,
                                          const apr_pollfd_t *descriptor)
{
    const apr_int16_t et_oneshot = APR_POLLET | APR_POLLONESHOT;

    if ((descriptor->reqevents & et_oneshot) == et_oneshot) {
        return APR_EINVAL;
    }
    if (descriptor->reqevents & APR_POLL_STRICT_REQEVENTS
                              & ~pollset->provider->options) {
        return APR_ENOTIMPL;
    }
    return (*pollset->provider->add)(pollset, descriptor);
}

APR_DECLARE(apr_status_t) apr_pollset_remove(apr_pollset_t *pollset,
                                             const apr_pollfd_t *descriptor)
{
    return (*pollset->provider->remove)(pollset, descriptor);
}

APR_DECLARE(apr_status_t) apr_pollset_poll(apr_pollset_t *pollset,
                                           apr_interval_time_t timeout,
                                           apr_int32_t *num,
                                           const apr_pollfd_t **descriptors)
{
    return (*pollset->provider->poll)(pollset, timeout, num, descriptors);
}

APR_DECLARE(apr_status_t) apr_pollset_poller_create(apr_pollset_poller_t **poller,
                                                    apr_pollset_t *pollset,
                                                    apr_int32_t max,
                                                    apr_pool_t *p)
{
    apr_pollset_poller_t *pr;
    apr_status_t rv;

    *poller = NULL;
    if (max <= 0) {
        return APR_EINVAL;
    }
    if (!pollset->provider->poller_poll
        || !(pollset->flags & APR_POLLSET_NOCOPY)) {
        return APR_ENOTIMPL;
    }
    pr = apr_pcalloc(p, sizeof(*pr));
    pr->pollset = pollset;
    pr->max = max;
    pr->results = apr_palloc(p, max * sizeof(*pr->results));
    if (pollset->provider->poller_create) {
        rv = (*pollset->provider->poller_create)(pr, p);
        if (rv != APR_SUCCESS) {
            return rv;
        }
    }
    *poller = pr;
    return APR_SUCCESS;
}

APR_DECLARE(apr_status_t) apr_pollset_poller_poll(apr_pollset_poller_t *poller,
                                                  apr_interval_time_t timeout,
                                                  apr_int32_t *num,
                                                  const apr_pollfd_t **descriptors)
{
    *num = 0;
    *descriptors = poller->results;
    return (*poller->pollset->provider->poller_poll)(poller, timeout, num);
}
