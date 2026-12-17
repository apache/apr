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

/* A pair of connected sockets made with APR's own socket calls, where the
 * system has no socketpair() for the family (Windows, or AF_INET[6]).
 */

#include "apr_arch_networkio.h"
#include "apr_network_io.h"
#include "apr_poll.h"
#include "apr_general.h"
#include "apr_strings.h"
#include "apr_file_io.h"
#include "apr_file_info.h"
#include "apr_portable.h"

/* How long the pair waits for its own connection or identifier */
#define SOCKET_PAIR_WAIT apr_time_from_sec(3)

/* The size of the random identifier that tells our peer apart */
#define SOCKET_PAIR_ID_LEN 8

/* The name of an AF_UNIX pair's listener in the temporary directory:
 * prefix, random bytes in hex, suffix
 */
#define SOCKET_PAIR_PREFIX  "apruds-"
#define SOCKET_PAIR_RANDOM  8
#define SOCKET_PAIR_SUFFIX  ".sock"

/* The identifiers and the temporary names are random: no shared path
 * without a random source
 */
#if APR_HAS_RANDOM

/* The address to make the pair on: the loopback for AF_INET[6], else a
 * random name in the temporary directory (APR's paths are UTF-8, as is
 * what Windows reads in sun_path)
 */
static apr_status_t socket_pair_addr(apr_sockaddr_t **sa, const char **path,
                                     int family, apr_pool_t *p)
{
    *path = NULL;

    if (family == APR_INET) {
        return apr_sockaddr_info_get(sa, "127.0.0.1", APR_INET, 0, 0, p);
    }
#if APR_HAVE_IPV6
    if (family == APR_INET6) {
        return apr_sockaddr_info_get(sa, "::1", APR_INET6, 0, 0, p);
    }
#endif
#if APR_HAVE_SOCKADDR_UN
    if (family == APR_UNIX) {
        static const char hex[] = "0123456789abcdef";
        unsigned char rnd[SOCKET_PAIR_RANDOM];
        char name[sizeof(SOCKET_PAIR_PREFIX) - 1 + 2 * SOCKET_PAIR_RANDOM +
                  sizeof(SOCKET_PAIR_SUFFIX)];
        const char *dir;
        char *full, *c;
        apr_status_t rv;
        int i;

        rv = apr_temp_dir_get(&dir, p);
        if (rv != APR_SUCCESS) {
            return rv;
        }
        rv = apr_generate_random_bytes(rnd, sizeof(rnd));
        if (rv != APR_SUCCESS) {
            return rv;
        }
        memcpy(name, SOCKET_PAIR_PREFIX, sizeof(SOCKET_PAIR_PREFIX) - 1);
        c = name + sizeof(SOCKET_PAIR_PREFIX) - 1;
        for (i = 0; i < SOCKET_PAIR_RANDOM; i++) {
            *c++ = hex[rnd[i] >> 4];
            *c++ = hex[rnd[i] & 15];
        }
        memcpy(c, SOCKET_PAIR_SUFFIX, sizeof(SOCKET_PAIR_SUFFIX));
        rv = apr_filepath_merge(&full, dir, name, APR_FILEPATH_NATIVE, p);
        if (rv != APR_SUCCESS) {
            return rv;
        }
        *path = full;
        return apr_sockaddr_info_get(sa, full, APR_UNIX, 0, 0, p);
    }
#endif
    return APR_ENOTIMPL;
}

/* Whether rv, from binding to the loopback, says the family has no loopback
 * address here (e.g. IPv6 disabled on it)
 */
static int socket_pair_no_loopback(apr_status_t rv)
{
#ifdef WIN32
    return rv == APR_FROM_OS_ERROR(WSAEADDRNOTAVAIL);
#else
    return rv == EADDRNOTAVAIL;
#endif
}

/* Wait for sock to be readable, up to timeout */
static apr_status_t socket_pair_wait(apr_socket_t *sock,
                                     apr_interval_time_t timeout)
{
    apr_pollfd_t pfd;
    apr_int32_t n;

    memset(&pfd, 0, sizeof(pfd));
    pfd.desc_type = APR_POLL_SOCKET;
    pfd.desc.s = sock;
    pfd.reqevents = APR_POLLIN;
    return apr_poll(&pfd, 1, &n, timeout);
}

/* Receive the identifier id on sock, before deadline: for a stream, the
 * first bytes must be it (APR_EINVAL otherwise); for datagrams, others
 * received before it (from another sender, before the connect, of any
 * size) are discarded, up to a few
 */
static apr_status_t socket_pair_recv_id(apr_socket_t *sock, int type,
                                        const unsigned char *id,
                                        apr_interval_time_t deadline)
{
    /* Room for a longer datagram than ours, to tell it apart */
    unsigned char buf[4 * SOCKET_PAIR_ID_LEN];
    apr_interval_time_t left;
    apr_size_t got = 0, len;
    apr_status_t rv;
    int tries = 0;

    for (;;) {
        /* Each receive gets the time left, not a full wait */
        left = deadline - apr_time_monotonic();
        if (left <= 0) {
            rv = APR_TIMEUP;
            break;
        }
        rv = apr_socket_timeout_set(sock, left);
        if (rv != APR_SUCCESS) {
            break;
        }
        if (type == SOCK_STREAM) {
            len = SOCKET_PAIR_ID_LEN - got;
            rv = apr_socket_recv(sock, (char *)buf + got, &len);
            if (rv != APR_SUCCESS) {
                break;
            }
            got += len;
            if (got < SOCKET_PAIR_ID_LEN && len > 0) {
                continue;
            }
            if (got != SOCKET_PAIR_ID_LEN || memcmp(buf, id, got) != 0) {
                rv = APR_EINVAL;
            }
            break;
        }
        len = sizeof(buf);
        rv = apr_socket_recv(sock, (char *)buf, &len);
#ifdef WIN32
        if (rv == APR_FROM_OS_ERROR(WSAEMSGSIZE)) {
            /* Longer than buf: not ours, discarded */
            rv = APR_SUCCESS;
            len = 0;
        }
#endif
        /* APR_EOF for an empty datagram: not ours either */
        if (rv != APR_SUCCESS && rv != APR_EOF) {
            break;
        }
        if (len == SOCKET_PAIR_ID_LEN && memcmp(buf, id, len) == 0) {
            break;
        }
        if (++tries >= 16) {
            rv = APR_EINVAL;
            break;
        }
    }
    if (rv == APR_SUCCESS) {
        rv = apr_socket_timeout_set(sock, -1);
    }
    return rv;
}

/* Connect to a listener of our own and accept the connection.  Ours sends
 * a random identifier first, which tells it apart from other connections
 * (made before it), closed and skipped.  Everything is bounded in time by
 * SOCKET_PAIR_WAIT.  A path is removed once connected.
 */
static apr_status_t socket_pair_stream(apr_socket_t **sock1,
                                       apr_socket_t **sock2, int family,
                                       apr_pool_t *p)
{
    unsigned char id[SOCKET_PAIR_ID_LEN];
    apr_socket_t *ls, *as = NULL, *cs = NULL;
    apr_sockaddr_t *sa, *ca;
    const char *path = NULL;
    apr_interval_time_t deadline;
    apr_interval_time_t left;
    apr_size_t len;
    apr_status_t rv;

    /* First, so that a system without the family fails here */
    rv = apr_socket_create(&ls, family, SOCK_STREAM, 0, p);
    if (rv != APR_SUCCESS) {
        return APR_STATUS_IS_EAFNOSUPPORT(rv) ? APR_ENOTIMPL : rv;
    }
    rv = apr_generate_random_bytes(id, sizeof(id));
    if (rv != APR_SUCCESS) {
        goto done;
    }
    rv = socket_pair_addr(&sa, &path, family, p);
    if (rv != APR_SUCCESS) {
        goto done;
    }
    if (path) {
        /* Removed below, once connected */
        apr_socket_opt_set(ls, APR_SO_UNIX_KEEP_FILE, 1);
    }
    rv = apr_socket_bind(ls, sa);
    if (rv != APR_SUCCESS) {
        if (!path && socket_pair_no_loopback(rv)) {
            rv = APR_ENOTIMPL;
        }
        path = NULL;
        goto done;
    }
    rv = apr_socket_listen(ls, 1);
    if (rv != APR_SUCCESS) {
        goto done;
    }
    rv = apr_socket_addr_get(&sa, APR_LOCAL, ls);
    if (rv != APR_SUCCESS) {
        goto done;
    }
    rv = apr_socket_create(&cs, family, SOCK_STREAM, 0, p);
    if (rv != APR_SUCCESS) {
        goto done;
    }
    deadline = apr_time_monotonic() + SOCKET_PAIR_WAIT;
    rv = apr_socket_timeout_set(cs, SOCKET_PAIR_WAIT);
    if (rv != APR_SUCCESS) {
        goto done;
    }
    rv = apr_socket_connect(cs, sa);
    if (rv != APR_SUCCESS) {
        goto done;
    }
    if (path) {
        /* Connected: nobody needs to find the listener anymore */
        apr_file_remove(path, p);
        path = NULL;
    }
    len = sizeof(id);
    rv = apr_socket_send(cs, (const char *)id, &len);
    if (rv != APR_SUCCESS) {
        goto done;
    }
    rv = apr_socket_timeout_set(cs, -1);
    if (rv != APR_SUCCESS) {
        goto done;
    }
    if (family != APR_UNIX) {
        /* Ours connects from there: others are skipped without a read */
        rv = apr_socket_addr_get(&ca, APR_LOCAL, cs);
        if (rv != APR_SUCCESS) {
            goto done;
        }
    }

    /* Ours is queued already, the wait is for a busy system or for other
     * connections queued before it
     */
    for (;;) {
        apr_sockaddr_t *ra;

        left = deadline - apr_time_monotonic();
        if (left <= 0) {
            rv = APR_TIMEUP;
            goto done;
        }
        rv = socket_pair_wait(ls, left);
        if (APR_STATUS_IS_EINTR(rv)) {
            continue;
        }
        if (rv != APR_SUCCESS) {
            goto done;
        }

        /* In p: a skipped connection leaves its socket's allocation there,
         * bounded by the deadline (and rare: our port is ephemeral)
         */
        rv = apr_socket_accept(&as, ls, p);
        if (rv != APR_SUCCESS) {
            as = NULL;
            /* Interrupted, or a connection gone before accepted: again */
            if (APR_STATUS_IS_EINTR(rv) || APR_STATUS_IS_ECONNABORTED(rv)) {
                continue;
            }
            goto done;
        }
        if (family != APR_UNIX
            && (apr_socket_addr_get(&ra, APR_REMOTE, as) != APR_SUCCESS
                || ra->port != ca->port)) {
            apr_socket_close(as);
            as = NULL;
            continue;
        }
        rv = socket_pair_recv_id(as, SOCK_STREAM, id, deadline);
        if (rv == APR_SUCCESS) {
            break;
        }
        /* Not ours (another identifier, closed, reset...): skipped, until
         * the deadline
         */
        apr_socket_close(as);
        as = NULL;
        if (APR_STATUS_IS_TIMEUP(rv)) {
            goto done;
        }
    }

done:
    apr_socket_close(ls);
    if (path) {
        apr_file_remove(path, p);
    }
    if (rv != APR_SUCCESS) {
        if (as) {
            apr_socket_close(as);
        }
        if (cs) {
            apr_socket_close(cs);
        }
        return rv;
    }
    *sock1 = as;
    *sock2 = cs;
    return APR_SUCCESS;
}

/* Two sockets bound to the loopback and connected to each other.  Each
 * sends the other a random identifier, discarding what came before it
 * (from another sender, before the connect), all within SOCKET_PAIR_WAIT.
 */
static apr_status_t socket_pair_dgram(apr_socket_t **sock1,
                                      apr_socket_t **sock2, int family,
                                      apr_pool_t *p)
{
    unsigned char id[2][SOCKET_PAIR_ID_LEN];
    apr_socket_t *s[2] = { NULL, NULL };
    apr_sockaddr_t *sa[2];
    const char *path;
    apr_interval_time_t deadline;
    apr_size_t len;
    apr_status_t rv;
    int i;

    if (family == APR_UNIX) {
        return APR_ENOTIMPL;
    }
    for (i = 0; i < 2; i++) {
        rv = apr_socket_create(&s[i], family, SOCK_DGRAM, 0, p);
        if (rv != APR_SUCCESS) {
            if (APR_STATUS_IS_EAFNOSUPPORT(rv)) {
                rv = APR_ENOTIMPL;
            }
            goto done;
        }
        rv = apr_generate_random_bytes(id[i], sizeof(id[i]));
        if (rv != APR_SUCCESS) {
            goto done;
        }
        rv = socket_pair_addr(&sa[i], &path, family, p);
        if (rv != APR_SUCCESS) {
            goto done;
        }
        rv = apr_socket_bind(s[i], sa[i]);
        if (rv != APR_SUCCESS) {
            if (socket_pair_no_loopback(rv)) {
                rv = APR_ENOTIMPL;
            }
            goto done;
        }
        rv = apr_socket_addr_get(&sa[i], APR_LOCAL, s[i]);
        if (rv != APR_SUCCESS) {
            goto done;
        }
    }
    for (i = 0; i < 2; i++) {
        rv = apr_socket_connect(s[i], sa[!i]);
        if (rv != APR_SUCCESS) {
            goto done;
        }
    }
    deadline = apr_time_monotonic() + SOCKET_PAIR_WAIT;
    for (i = 0; i < 2; i++) {
        len = sizeof(id[i]);
        rv = apr_socket_send(s[i], (const char *)id[i], &len);
        if (rv != APR_SUCCESS) {
            goto done;
        }
        rv = socket_pair_recv_id(s[!i], SOCK_DGRAM, id[i], deadline);
        if (rv != APR_SUCCESS) {
            goto done;
        }
    }

done:
    if (rv != APR_SUCCESS) {
        for (i = 0; i < 2; i++) {
            if (s[i]) {
                apr_socket_close(s[i]);
            }
        }
        return rv;
    }
    *sock1 = s[0];
    *sock2 = s[1];
    return APR_SUCCESS;
}

static apr_status_t socket_pair_connect(apr_socket_t **sock1,
                                        apr_socket_t **sock2, int family,
                                        int type, apr_pool_t *p)
{
    *sock1 = *sock2 = NULL;

    if (type != SOCK_STREAM && type != SOCK_DGRAM) {
        return APR_ENOTIMPL;
    }
    if (family != APR_INET
#if APR_HAVE_IPV6
        && family != APR_INET6
#endif
#if APR_HAVE_SOCKADDR_UN
        && family != APR_UNIX
#endif
        ) {
        return APR_ENOTIMPL;
    }

    /* The listener and the addresses are allocated in p too (no subpool,
     * no allocator lock): they last as long as the pair's sockets
     */
    if (type == SOCK_STREAM) {
        return socket_pair_stream(sock1, sock2, family, p);
    }
    return socket_pair_dgram(sock1, sock2, family, p);
}

#else /* !APR_HAS_RANDOM */

static apr_status_t socket_pair_connect(apr_socket_t **sock1,
                                        apr_socket_t **sock2, int family,
                                        int type, apr_pool_t *p)
{
    *sock1 = *sock2 = NULL;
    return APR_ENOTIMPL;
}

#endif /* APR_HAS_RANDOM */

#if APR_HAVE_SOCKADDR_UN && defined(HAVE_SOCKETPAIR)
/* socketpair(), close-on-exec, for AF_UNIX on Unix */
static apr_status_t socket_pair_native(apr_socket_t **sock1,
                                       apr_socket_t **sock2, int type,
                                       apr_pool_t *p)
{
    apr_socket_t **socks[2];
    apr_os_sock_t sds[2];
    apr_status_t rv;
    int flags = 0, i;

#ifdef HAVE_SOCK_CLOEXEC
    flags |= SOCK_CLOEXEC;
#endif
    if (socketpair(APR_UNIX, type | flags, 0, sds) < 0) {
        return errno;
    }
#ifndef HAVE_SOCK_CLOEXEC
    for (i = 0; i < 2; i++) {
        int fdflags = fcntl(sds[i], F_GETFD);

        if (fdflags == -1
            || fcntl(sds[i], F_SETFD, fdflags | FD_CLOEXEC) == -1) {
            rv = errno;
            close(sds[0]);
            close(sds[1]);
            return rv;
        }
    }
#endif

    socks[0] = sock1;
    socks[1] = sock2;
    for (i = 0; i < 2; i++) {
        apr_os_sock_info_t info;

        memset(&info, 0, sizeof(info));
        info.os_sock = &sds[i];
        info.family = APR_UNIX;
        info.type = type;
        rv = apr_os_sock_make(socks[i], &info, p);
        if (rv != APR_SUCCESS) {
            if (i > 0) {
                apr_socket_close(*socks[0]);
            }
            else {
                close(sds[0]);
            }
            close(sds[1]);
            return rv;
        }
        /* The peer is known: the other end, with no address */
        (*socks[i])->remote_addr_unknown = 0;
    }
    return APR_SUCCESS;
}
#endif

APR_DECLARE(apr_status_t) apr_socket_pair_create(apr_socket_t **sock1,
                                                 apr_socket_t **sock2,
                                                 int family, int type,
                                                 apr_pool_t *cont)
{
#if APR_HAVE_SOCKADDR_UN && defined(HAVE_SOCKETPAIR)
    if (family == APR_UNIX) {
        *sock1 = *sock2 = NULL;
        return socket_pair_native(sock1, sock2, type, cont);
    }
#endif
    return socket_pair_connect(sock1, sock2, family, type, cont);
}
