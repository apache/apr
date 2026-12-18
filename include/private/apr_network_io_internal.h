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

#ifndef APR_NETWORK_IO_INTERNAL_H
#define APR_NETWORK_IO_INTERNAL_H

/* Internals of the sockets shared by the platforms' network_io code, as
 * inline functions (no exported symbol).
 */

#include "apr_arch_networkio.h" /* the platform's: apr_socket_t, options */
#include "apr_strings.h"        /* apr_pstrdup() */
#include "apr_general.h"        /* APR_OFFSETOF(), APR_STATIC_ASSERT() */
#include "apr_file_io.h"        /* apr_file_remove() */
#define APR_WANT_STRFUNC
#define APR_WANT_MEMFUNC
#include "apr_want.h"           /* strcmp(), memcmp() */

/* A name of a socket's address: its own copy unless it has it already, so
 * that repeated copies of the same address don't grow the pool
 */
static APR_INLINE char *apr__sockaddr_copy_name(char *own, const char *name,
                                                apr_pool_t *p)
{
    if (!name) {
        return NULL;
    }
    if (own && strcmp(own, name) == 0) {
        return own;
    }
    return apr_pstrdup(p, name);
}

/* The system may return an AF_UNIX address (of salen bytes) whose sun_path
 * has no NUL, filled up or not: NUL-terminate it just past, the address's
 * union has room there (sockaddr_storage), so that it can be read as a string
 */
static APR_INLINE void apr__sockaddr_unix_terminate(apr_sockaddr_t *sa)
{
#if APR_HAVE_SOCKADDR_UN
    APR_STATIC_ASSERT(sizeof(sa->sa) > sizeof(struct sockaddr_un),
                      "no room for a NUL past sun_path in apr_sockaddr_t");

    if (sa->sa.unx.sun_family == AF_UNIX) {
        const apr_size_t path = APR_OFFSETOF(struct sockaddr_un, sun_path);
        apr_size_t end = path + sizeof(sa->sa.unx.sun_path);

        if ((apr_size_t)sa->salen > path && (apr_size_t)sa->salen < end) {
            /* GCC 15 with ASan warns if this indexes the union */
            sa->sa.unx.sun_path[sa->salen - path] = '\0';
        }
        else {
            ((char *)&sa->sa)[end] = '\0';
        }
    }
#else
    (void)sa;
#endif
}

/* *dst = *src, without reading past src->salen: the apr_sockaddr_t of a caller
 * built with APR 1.7 on Windows is smaller
 */
static APR_INLINE void apr__sockaddr_assign(apr_sockaddr_t *dst,
                                            const apr_sockaddr_t *src)
{
    memcpy(dst, src, APR_OFFSETOF(apr_sockaddr_t, sa));
    memset(&dst->sa, 0, sizeof(dst->sa));
    /* salen may be more than there is room for (a long AF_UNIX path on macOS) */
    memcpy(&dst->sa, &src->sa,
           (apr_size_t)src->salen < sizeof(dst->sa) ? (apr_size_t)src->salen
                                                    : sizeof(dst->sa));
}

/* dst, an address of a socket, takes a copy of src and then owns everything
 * it refers to: dst keeps its pool, gets no list and its own names.  A
 * socket's address is a single one (bound, connected to, or the listener's),
 * never the list of a name's resolution.
 */
static APR_INLINE void apr__sockaddr_copy_from(apr_sockaddr_t *dst,
                                               const apr_sockaddr_t *src)
{
    apr_pool_t *pool = dst->pool;
    char *hostname = dst->hostname;
    char *servname = dst->servname;

    if (dst != src) {
        apr__sockaddr_assign(dst, src);
    }
    dst->pool = pool;
    dst->next = NULL;
    dst->hostname = apr__sockaddr_copy_name(hostname, src->hostname, pool);
    dst->servname = apr__sockaddr_copy_name(servname, src->servname, pool);
    apr_sockaddr_vars_set(dst, dst->family, dst->port);
}


/* The addresses of a socket once the system has bound, accepted or
 * connected it, and the removal of a bound AF_UNIX socket's file, shared by
 * the Unix and Windows sockets.c (not OS/2's, whose apr_socket_t differs).
 */
#ifndef OS2

#if APR_HAVE_SOCKADDR_UN
#define GENERIC_INADDR_ANY_LEN  sizeof(struct sockaddr_un)
#else
#define GENERIC_INADDR_ANY_LEN  16
#endif

/* big enough for IPv4, IPv6 and optionally sun_path */
static const char generic_inaddr_any[GENERIC_INADDR_ANY_LEN] = {0};

/* sock is bound to sa */
static APR_INLINE void apr__socket_bind_done(apr_socket_t *sock,
                                             const apr_sockaddr_t *sa)
{
    /* The socket's own copy, the caller's may not live as long */
    apr__sockaddr_copy_from(sock->local_addr, sa);
#if APR_HAVE_SOCKADDR_UN
    if (sock->local_addr->family == APR_UNIX) {
        sock->bound = 1;
        sock->local_port_unknown = 1;
    }
    else
#endif
    /* sin_port and sin6_port are at the same offset (RFC 3493) */
    if (sock->local_addr->sa.sin.sin_port == 0) {
        sock->local_port_unknown = 1; /* ephemeral port */
    }
}

/* new is accepted by the listener sock, new's remote address being set
 * already (but for AF_UNIX)
 */
static APR_INLINE void apr__socket_accept_done(apr_socket_t *new,
                                               apr_socket_t *sock)
{
    /* The listener's address, copied into the accepted socket's (in its
     * own pool, so that nothing is allocated from the listener's pool
     * which is not freed until the process goes down)
     */
    apr__sockaddr_copy_from(new->local_addr, sock->local_addr);
#if APR_HAVE_SOCKADDR_UN
    if (sock->local_addr->sa.sin.sin_family == AF_UNIX) {
        apr__sockaddr_copy_from(new->remote_addr, sock->local_addr);
    }
    else
#endif
    new->remote_addr->port = ntohs(new->remote_addr->sa.sin.sin_port);
    if (sock->local_port_unknown) {
        /* not likely for a listening socket, but theoretically possible :) */
        new->local_port_unknown = 1;
    }

#if APR_TCP_NODELAY_INHERITED
    if (apr_is_option_set(sock, APR_TCP_NODELAY) == 1) {
        apr_set_option(new, APR_TCP_NODELAY, 1);
    }
#endif /* TCP_NODELAY_INHERITED */
#if APR_O_NONBLOCK_INHERITED
    if (apr_is_option_set(sock, APR_SO_NONBLOCK) == 1) {
        apr_set_option(new, APR_SO_NONBLOCK, 1);
    }
#endif /* APR_O_NONBLOCK_INHERITED */

    if (sock->local_interface_unknown
        || memcmp(sock->local_addr->ipaddr_ptr, generic_inaddr_any,
                  sock->local_addr->ipaddr_len) == 0) {
        /* If the interface address inside the listening socket's local_addr wasn't
         * up-to-date, we don't know local interface of the connected socket either.
         *
         * If the listening socket was not bound to a specific interface, we
         * don't know the local_addr of the connected socket.
         */
        new->local_interface_unknown = 1;
    }
}

/* sock is connected (or connecting) to sa */
static APR_INLINE void apr__socket_connect_done(apr_socket_t *sock,
                                                const apr_sockaddr_t *sa)
{
    if (memcmp(sa->ipaddr_ptr, generic_inaddr_any, sa->ipaddr_len) != 0) {
        /* A real remote address was passed in.  If the unspecified
         * address was used, the actual remote addr will have to be
         * determined using getpeername() if required. */
        sock->remote_addr_unknown = 0;

        /* The socket's own copy, with the names it was connected by */
        apr__sockaddr_copy_from(sock->remote_addr, sa);
    }
    else {
        sock->remote_addr_unknown = 1;
        sock->remote_addr->hostname = sock->remote_addr->servname = NULL;
    }

    if (sock->local_addr->port == 0) {
        /* connect() got us an ephemeral port */
        sock->local_port_unknown = 1;
    }
#if APR_HAVE_SOCKADDR_UN
    if (sock->local_addr->sa.sin.sin_family == AF_UNIX) {
        /* Assign connect address as local (the socket's own copy), as a
         * stand-in for an unbound socket's unnamed address; a bound one
         * has its own path
         */
        if (!sock->bound) {
            apr__sockaddr_copy_from(sock->local_addr, sa);
        }
    }
    else
#endif
    if (memcmp(sock->local_addr->ipaddr_ptr, generic_inaddr_any,
               sock->local_addr->ipaddr_len) == 0) {
        /* not bound to specific local interface; connect() had to assign
         * one for the socket
         */
        sock->local_interface_unknown = 1;
    }
}

/* Remove the file of a bound AF_UNIX socket, unless kept: the path the
 * system bound (sun_path), the address's hostname may lack
 */
static APR_INLINE void apr__socket_remove_file(apr_socket_t *sock)
{
#if APR_HAVE_SOCKADDR_UN
    if (sock->bound && sock->local_addr->family == APR_UNIX
        && !apr_is_option_set(sock, APR_SO_UNIX_KEEP_FILE)
        && sock->local_addr->sa.unx.sun_path[0] != '\0') {
        /* XXX: Check for return values ? */
        apr_file_remove(sock->local_addr->sa.unx.sun_path, sock->pool);
        sock->bound = 0; /* once, in case of another close */
    }
#else
    (void)sock;
#endif
}

#endif /* !OS2 */

#endif /* APR_NETWORK_IO_INTERNAL_H */
