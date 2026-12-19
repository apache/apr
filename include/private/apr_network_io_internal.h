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

#if APR_HAVE_SOCKADDR_UN
/* An AF_UNIX path may fill sun_path with no NUL: the union has room for one
 * right past it, which apr__sockaddr_unix_pathlen() reads and
 * apr__sockaddr_unix_set() and apr__sockaddr_assign() write
 */
APR_STATIC_ASSERT(sizeof(((apr_sockaddr_t *)0)->sa) > sizeof(struct sockaddr_un),
                  "no room for a NUL past sun_path in apr_sockaddr_t");
#endif

/* Set up an AF_UNIX address from its first len bytes: the system's length
 * when the system filled it, or sizeof(struct sockaddr_un) for a path that
 * is already NUL-terminated.
 *
 * The path ends at its first NUL within len, else at len (at most the end
 * of sun_path).  A NUL is written right after it, inside sun_path or just
 * past it (the union has room there).  salen is then the path's offset
 * plus its length, as SUN_LEN() gives, and ipaddr_ptr, ipaddr_len and
 * addr_str_len describe the path.  An unnamed address (len up to the
 * path's offset) gets an empty path.
 *
 * Nothing is written past that NUL, since sa may be a caller's address and
 * smaller than ours (built with APR 1.7 on Windows).
 */
static APR_INLINE void apr__sockaddr_unix_set(apr_sockaddr_t *sa, apr_size_t len)
{
#if APR_HAVE_SOCKADDR_UN
    if (sa->sa.unx.sun_family == AF_UNIX) {
        const apr_size_t off = APR_OFFSETOF(struct sockaddr_un, sun_path);
        char *path = sa->sa.unx.sun_path;
        apr_size_t n = 0;

        if (len > off) {
            const char *nul;

            n = len - off;
            if (n > sizeof(sa->sa.unx.sun_path)) {
                n = sizeof(sa->sa.unx.sun_path);
            }
            nul = memchr(path, '\0', n);
            if (nul) {
                n = nul - path;
            }
        }
        path[n] = '\0';
        sa->salen = (apr_socklen_t)(off + n);
        sa->ipaddr_ptr = path;
        sa->ipaddr_len = (int)n;
        sa->addr_str_len = (int)n + 1;
    }
#else
    (void)sa;
    (void)len;
#endif
}

#if APR_HAVE_SOCKADDR_UN
/* The length of an AF_UNIX address's path, up to its NUL (just past
 * sun_path for a path filling it: the union has room there)
 */
static APR_INLINE apr_size_t apr__sockaddr_unix_pathlen(const apr_sockaddr_t *sa)
{
    const char *path = sa->sa.unx.sun_path;
    const char *nul = memchr(path, '\0', sizeof(sa->sa.unx.sun_path) + 1);

    return nul ? (apr_size_t)(nul - path) : sizeof(sa->sa.unx.sun_path);
}
#endif

/* The length of sa's address, to give the system or to copy, from the
 * address itself (salen may be wrong in a caller's apr_sockaddr_t): an IP
 * family's own size, an AF_UNIX path's (up to its NUL or the end of
 * sun_path), salen within the union for another family.  IP and AF_UNIX
 * addresses are thus read within their own size, which fits an APR 1.7
 * apr_sockaddr_t on Windows; another family's address comes from the
 * system, in APR's own structs.
 */
static APR_INLINE apr_socklen_t apr__sockaddr_len(const apr_sockaddr_t *sa)
{
    switch (sa->family) {
    case APR_INET:
        return sizeof(struct sockaddr_in);
#if APR_HAVE_IPV6
    case APR_INET6:
        return sizeof(struct sockaddr_in6);
#endif
#if APR_HAVE_SOCKADDR_UN
    case APR_UNIX:
        return (apr_socklen_t)(APR_OFFSETOF(struct sockaddr_un, sun_path) + apr__sockaddr_unix_pathlen(sa));
#endif
    default:
        return ((apr_size_t)sa->salen < sizeof(sa->sa)) ? sa->salen : (apr_socklen_t)sizeof(sa->sa);
    }
}

/* Whether from, filled by recvfrom() on sock, is an unnamed AF_UNIX sender's
 * (no address, or its family only), the family being set then
 */
static APR_INLINE int apr__sockaddr_unix_unnamed(apr_sockaddr_t *from, const apr_socket_t *sock)
{
#if APR_HAVE_SOCKADDR_UN
    if (sock->local_addr->family == APR_UNIX
        && (apr_size_t)from->salen <= APR_OFFSETOF(struct sockaddr_un, sun_path)) {
        from->sa.unx.sun_family = AF_UNIX;
        return 1;
    }
#else
    (void)from;
    (void)sock;
#endif
    return 0;
}

/* *dst = *src, not reading past src's address (a caller's apr_sockaddr_t
 * may be smaller, built with APR 1.7 on Windows): sa is the last member, so
 * the fields before it and the address (an AF_UNIX path, NUL-terminated in
 * dst) go at once.  That's at most sizeof(dst->sa): an IP address is its
 * family's size, an AF_UNIX path is bounded by sun_path with room for its
 * NUL.  The caller then completes dst with apr_sockaddr_vars_set().
 */
static APR_INLINE void apr__sockaddr_assign(apr_sockaddr_t *dst, const apr_sockaddr_t *src)
{
    apr_size_t len = apr__sockaddr_len(src);

    memcpy(dst, src, APR_OFFSETOF(apr_sockaddr_t, sa) + len);
#if APR_HAVE_SOCKADDR_UN
    if (src->family == APR_UNIX) {
        /* src's path may fill sun_path with no NUL, dst has room for one */
        ((char *)&dst->sa)[len] = '\0';
    }
#endif
}

/* Zero the bytes past the address in sa, one of a socket's own (returned by
 * apr_socket_addr_get()), so that what an earlier and longer address left
 * there doesn't show
 */
static APR_INLINE void apr__sockaddr_zero_tail(apr_sockaddr_t *sa)
{
    apr_size_t len = apr__sockaddr_len(sa);

#if APR_HAVE_SOCKADDR_UN
    if (sa->family == APR_UNIX) {
        len++; /* the NUL following the path */
    }
#endif
    memset((char *)&sa->sa + len, 0, sizeof(sa->sa) - len);
}

/* sa, an address of a socket from apr_os_sock_make(), takes the system's at
 * os, given with no length: that of the socket's family (a whole sockaddr_un
 * for AF_UNIX, its path ending at a NUL)
 */
static APR_INLINE void apr__sockaddr_os_set(apr_sockaddr_t *sa, const struct sockaddr *os)
{
    apr_size_t len = sa->salen;

#if APR_HAVE_SOCKADDR_UN
    if (sa->family == APR_UNIX) {
        len = sizeof(struct sockaddr_un);
    }
#endif
    memcpy(&sa->sa, os, len);
    apr__sockaddr_unix_set(sa, len);
    /* sin_port and sin6_port are at the same offset (RFC 3493) */
    sa->port = ntohs(sa->sa.sin.sin_port);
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
    apr__sockaddr_zero_tail(dst);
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
    int known;

#if APR_HAVE_SOCKADDR_UN
    if (sa->family == APR_UNIX) {
        /* From the path: an empty one (unnamed) is unknown, and the
         * caller's ipaddr_ptr and ipaddr_len are not trusted
         */
        known = (apr__sockaddr_unix_pathlen(sa) != 0);
    }
    else
#endif
    known = (memcmp(sa->ipaddr_ptr, generic_inaddr_any, sa->ipaddr_len) != 0);

    if (known) {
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
