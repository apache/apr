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

/* What APR_POLLSET_DEFAULT resolves to, and what an explicit method falls
 * back to.  WSAPoll() is favored on Windows.
 */
#ifdef WIN32
static apr_pollset_method_e pollset_default_method = APR_POLLSET_POLL;
#else
static apr_pollset_method_e pollset_default_method = POLLSET_DEFAULT_METHOD;
#endif
#if defined(HAVE_KQUEUE)
extern const apr_pollcb_provider_t *apr_pollcb_provider_kqueue;
#endif
#if defined(HAVE_PORT_CREATE)
extern const apr_pollcb_provider_t *apr_pollcb_provider_port;
#endif
#if defined(HAVE_EPOLL)
extern const apr_pollcb_provider_t *apr_pollcb_provider_epoll;
#endif
#if defined(HAVE_POLL)
extern const apr_pollcb_provider_t *apr_pollcb_provider_poll;
#endif
#ifdef WIN32
extern const apr_pollcb_provider_t *apr_pollcb_provider_afd;
#endif
extern const apr_pollcb_provider_t *apr_pollcb_provider_select;

static const apr_pollcb_provider_t *pollcb_provider(apr_pollset_method_e method)
{
    const apr_pollcb_provider_t *provider = NULL;
    switch (method) {
        case APR_POLLSET_KQUEUE:
#if defined(HAVE_KQUEUE)
            provider = apr_pollcb_provider_kqueue;
#endif
        break;
        case APR_POLLSET_PORT:
#if defined(HAVE_PORT_CREATE)
            provider = apr_pollcb_provider_port;
#endif
        break;
        case APR_POLLSET_EPOLL:
#if defined(HAVE_EPOLL)
            provider = apr_pollcb_provider_epoll;
#endif
        break;
        case APR_POLLSET_POLL:
#if defined(HAVE_POLL)
            provider = apr_pollcb_provider_poll;
#endif
        break;
        case APR_POLLSET_AFD:
#ifdef WIN32
            provider = apr_pollcb_provider_afd;
#endif
        break;
        case APR_POLLSET_SELECT:
            provider = apr_pollcb_provider_select;
        break;
        case APR_POLLSET_AIO_MSGQ:
        case APR_POLLSET_DEFAULT:
        break;
    }
    return provider;
}

/* Whether the pollcb has the wakeup pipe or socket.  It has none with the
 * provider's own wakeup.
 */
static int pollcb_has_wakeup(apr_pollcb_t *pollcb)
{
    return (!pollcb->provider->wakeup
            && poll_has_wakeup(pollcb->provider->method, pollcb->flags, 1));
}

static apr_status_t pollcb_cleanup(void *p)
{
    apr_pollcb_t *pollcb = (apr_pollcb_t *) p;

    if (pollcb->provider->cleanup) {
        (*pollcb->provider->cleanup)(pollcb);
    }
    if (pollcb_has_wakeup(pollcb)) {
#if WAKEUP_USES_PIPE
        apr_poll_close_wakeup_pipe(pollcb->wakeup_pipe);
#else
        apr_poll_close_wakeup_socket(pollcb->wakeup_socket);
#endif
    }

    return APR_SUCCESS;
}

/* Undo the provider's create when the creation fails after it, before the
 * pool cleanup is registered
 */
static apr_status_t pollcb_create_failed(apr_pollcb_t *pollcb,
                                         apr_status_t rv)
{
    if (pollcb->provider->cleanup) {
        (*pollcb->provider->cleanup)(pollcb);
    }
    return rv;
}

APR_DECLARE(apr_status_t) apr_pollcb_create_ex(apr_pollcb_t **ret_pollcb,
                                               apr_uint32_t size,
                                               apr_pool_t *p,
                                               apr_uint32_t flags,
                                               apr_pollset_method_e method)
{
    apr_status_t rv;
    apr_pollcb_t *pollcb;
    const apr_pollcb_provider_t *provider = NULL;

    *ret_pollcb = NULL;

    if (method == APR_POLLSET_DEFAULT)
        method = pollset_default_method;
    while (provider == NULL) {
        provider = pollcb_provider(method);
        if (!provider) {
            if ((flags & APR_POLLSET_NODEFAULT) == APR_POLLSET_NODEFAULT)
                return APR_ENOTIMPL;
            if (method == pollset_default_method)
                return APR_ENOTIMPL;
            method = pollset_default_method;
        }
    }

    pollcb = apr_pcalloc(p, sizeof(*pollcb));
    pollcb->flags = flags;
    pollcb->pool = p;
    pollcb->provider = provider;
    /* Add room for the wakeup descriptor */
    pollcb->nalloc = size + pollcb_has_wakeup(pollcb);

    rv = (*provider->create)(pollcb, pollcb->nalloc, p, flags);
    if (rv == APR_ENOTIMPL) {
        if (method == pollset_default_method) {
            return rv;
        }

        if ((flags & APR_POLLSET_NODEFAULT) == APR_POLLSET_NODEFAULT) {
            return rv;
        }

        /* Try with default provider */
        provider = pollcb_provider(pollset_default_method);
        if (!provider) {
            return APR_ENOTIMPL;
        }
        pollcb->provider = provider;
        pollcb->nalloc = size + pollcb_has_wakeup(pollcb);
        rv = (*provider->create)(pollcb, pollcb->nalloc, p, flags);
        if (rv != APR_SUCCESS) {
            return rv;
        }
    }
    else if (rv != APR_SUCCESS) {
        return rv;
    }

    if (pollcb_has_wakeup(pollcb)) {
#if WAKEUP_USES_PIPE
        /* Create wakeup pipe */
        if ((rv = apr_poll_create_wakeup_pipe(pollcb->pool, &pollcb->wakeup_pfd,
                                              pollcb->wakeup_pipe))
            != APR_SUCCESS) {
            return pollcb_create_failed(pollcb, rv);
        }
#else
        /* Create wakeup socket */
        if ((rv = apr_poll_create_wakeup_socket(pollcb->pool, &pollcb->wakeup_pfd,
                                                pollcb->wakeup_socket))
            != APR_SUCCESS) {
            return pollcb_create_failed(pollcb, rv);
        }
#endif

        if ((rv = apr_pollcb_add(pollcb, &pollcb->wakeup_pfd)) != APR_SUCCESS) {
            return pollcb_create_failed(pollcb, rv);
        }
    }
    if (pollcb_has_wakeup(pollcb) || provider->cleanup)
        apr_pool_cleanup_register(p, pollcb, pollcb_cleanup,
                                  apr_pool_cleanup_null);

    *ret_pollcb = pollcb;
    return APR_SUCCESS;
}

APR_DECLARE(apr_status_t) apr_pollcb_create(apr_pollcb_t **pollcb,
                                            apr_uint32_t size,
                                            apr_pool_t *p,
                                            apr_uint32_t flags)
{
    apr_pollset_method_e method = APR_POLLSET_DEFAULT;
    return apr_pollcb_create_ex(pollcb, size, p, flags, method);
}

APR_DECLARE(apr_status_t) apr_pollcb_add(apr_pollcb_t *pollcb,
                                         apr_pollfd_t *descriptor)
{
    const apr_int16_t et_oneshot = APR_POLLET | APR_POLLONESHOT;

    if ((descriptor->reqevents & et_oneshot) == et_oneshot) {
        return APR_EINVAL;
    }
    if (descriptor->reqevents & APR_POLL_STRICT_REQEVENTS
                              & ~pollcb->provider->options) {
        return APR_ENOTIMPL;
    }
    return (*pollcb->provider->add)(pollcb, descriptor);
}

APR_DECLARE(apr_status_t) apr_pollcb_remove(apr_pollcb_t *pollcb,
                                            apr_pollfd_t *descriptor)
{
    return (*pollcb->provider->remove)(pollcb, descriptor);
}


APR_DECLARE(apr_status_t) apr_pollcb_poll(apr_pollcb_t *pollcb,
                                          apr_interval_time_t timeout,
                                          apr_pollcb_cb_t func,
                                          void *baton)
{
    return (*pollcb->provider->poll)(pollcb, timeout, func, baton);
}

APR_DECLARE(apr_status_t) apr_pollcb_wakeup(apr_pollcb_t *pollcb)
{
    /* Not for the wakeup pipe implied by the poll and select methods */
    if (!(pollcb->flags & APR_POLLSET_WAKEABLE))
        return APR_EINIT;

    if (pollcb->provider->wakeup) {
        return (*pollcb->provider->wakeup)(pollcb);
    }
    return pollcb_send_wakeup(pollcb);
}

APR_DECLARE(const char *) apr_pollcb_method_name(apr_pollcb_t *pollcb)
{
    return pollcb->provider->name;
}

APR_DECLARE(apr_poll_method_e) apr_pollcb_method_get(apr_pollcb_t *pollcb)
{
    return pollcb->provider->method;
}
