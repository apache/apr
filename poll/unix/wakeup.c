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
#include "apr_arch_file_io.h"
#include "apr_arch_networkio.h"
#include "apr_arch_poll_private.h"
#include "apr_arch_inherit.h"

#if !APR_FILES_AS_SOCKETS

#ifdef WIN32

/* An AF_UNIX socket pair where available (Windows 10 1803 and later),
 * else one through the loopback
 */
apr_status_t apr_poll_create_wakeup_socket(apr_pool_t *pool, apr_pollfd_t *pfd,
                                           apr_socket_t **wakeup_socket)
{
    apr_status_t rv;

#if APR_HAVE_SOCKADDR_UN
    rv = apr_socket_pair_create(&wakeup_socket[0], &wakeup_socket[1],
                                APR_UNIX, SOCK_STREAM, pool);
    if (rv != APR_SUCCESS)
#endif
    {
        rv = apr_socket_pair_create(&wakeup_socket[0], &wakeup_socket[1],
                                    APR_INET, SOCK_STREAM, pool);
        if (rv != APR_SUCCESS) {
            return rv;
        }
    }
    /* read end of the pair is non-blocking */
    apr_socket_timeout_set(wakeup_socket[0], 0);

    pfd->reqevents = APR_POLLIN;
    pfd->desc_type = APR_POLL_SOCKET;
    pfd->desc.s = wakeup_socket[0];
    return APR_SUCCESS;
}

apr_status_t apr_poll_close_wakeup_socket(apr_socket_t **wakeup_socket)
{
    apr_status_t rv0 = APR_SUCCESS;
    apr_status_t rv1 = APR_SUCCESS;

    /* Close both sides of the wakeup socket pair */
    if (wakeup_socket[0]) {
        rv0 = apr_socket_close(wakeup_socket[0]);
        wakeup_socket[0] = NULL;
    }
    if (wakeup_socket[1]) {
        rv1 = apr_socket_close(wakeup_socket[1]);
        wakeup_socket[1] = NULL;
    }
    return rv0 ? rv0 : rv1;
}

#else /* !WIN32 */

apr_status_t apr_poll_create_wakeup_pipe(apr_pollfd_t *pfd, apr_file_t **wakeup_pipe)
{
    return APR_ENOTIMPL;
}

apr_status_t apr_poll_close_wakeup_pipe(apr_file_t **wakeup_pipe)
{
    return APR_ENOTIMPL;
}

#endif /* !WIN32 */

#else  /* APR_FILES_AS_SOCKETS */

apr_status_t apr_poll_create_wakeup_pipe(apr_pool_t *pool, apr_pollfd_t *pfd,
                                         apr_file_t **wakeup_pipe)
{
    apr_status_t rv;

    /* Read end of the pipe is non-blocking */
    if ((rv = apr_file_pipe_create_ex(&wakeup_pipe[0], &wakeup_pipe[1],
                                      APR_WRITE_BLOCK, pool)))
        return rv;

    pfd->p = pool;
    pfd->reqevents = APR_POLLIN;
    pfd->desc_type = APR_POLL_FILE;
    pfd->desc.f = wakeup_pipe[0];

    {
        int flags;

        if ((flags = fcntl(wakeup_pipe[0]->filedes, F_GETFD)) == -1)
            return errno;

        flags |= FD_CLOEXEC;
        if (fcntl(wakeup_pipe[0]->filedes, F_SETFD, flags) == -1)
            return errno;
    }
    {
        int flags;

        if ((flags = fcntl(wakeup_pipe[1]->filedes, F_GETFD)) == -1)
            return errno;

        flags |= FD_CLOEXEC;
        if (fcntl(wakeup_pipe[1]->filedes, F_SETFD, flags) == -1)
            return errno;
    }

    return APR_SUCCESS;
}

apr_status_t apr_poll_close_wakeup_pipe(apr_file_t **wakeup_pipe)
{
    apr_status_t rv0 = APR_SUCCESS;
    apr_status_t rv1 = APR_SUCCESS;

    /* Close both sides of the wakeup pipe */
    if (wakeup_pipe[0]) {
        rv0 = apr_file_close(wakeup_pipe[0]);
        wakeup_pipe[0] = NULL;
    }
    if (wakeup_pipe[1]) {
        rv1 = apr_file_close(wakeup_pipe[1]);
        wakeup_pipe[1] = NULL;
    }
    return rv0 ? rv0 : rv1;
}

#endif /* APR_FILES_AS_SOCKETS */

#if WAKEUP_USES_PIPE
/* Write to the wakeup pipe, unless written already and not drained since.
 */
apr_status_t apr_poll_send_wakeup_pipe(volatile apr_uint32_t *wakeup_set, apr_file_t **wakeup_pipe)
{
    if (apr_atomic_cas32(wakeup_set, 1, 0) == 0) {
        return apr_file_putc(1, wakeup_pipe[1]);
    }
    return APR_SUCCESS;
}

/* Read and discard whatever is in the wakeup pipe.
 */
void apr_poll_drain_wakeup_pipe(volatile apr_uint32_t *wakeup_set, apr_file_t **wakeup_pipe)
{
    char ch;

    (void)apr_file_getc(&ch, wakeup_pipe[0]);
    apr_atomic_set32(wakeup_set, 0);
}
#else
/* Write to the wakeup socket, unless written already and not drained since.
 */
apr_status_t apr_poll_send_wakeup_socket(volatile apr_uint32_t *wakeup_set, apr_socket_t **wakeup_socket)
{
    if (apr_atomic_cas32(wakeup_set, 1, 0) == 0) {
        apr_size_t len = 1;
        return apr_socket_send(wakeup_socket[1], "\1", &len);
    }
    return APR_SUCCESS;
}

/* Read and discard whatever is in the wakeup socket.
 */
void apr_poll_drain_wakeup_socket(volatile apr_uint32_t *wakeup_set, apr_socket_t **wakeup_socket)
{
    char ch;
    apr_size_t len = 1;

    (void)apr_socket_recv(wakeup_socket[0], &ch, &len);
    apr_atomic_set32(wakeup_set, 0);
}
#endif
