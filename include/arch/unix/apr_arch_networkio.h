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

#ifndef NETWORK_IO_H
#define NETWORK_IO_H

#include "apr.h"
#include "apr_private.h"
#include "apr_network_io.h"
#include "apr_errno.h"
#include "apr_general.h"
#include "apr_lib.h"
#ifndef WAITIO_USES_POLL
#include "apr_poll.h"
#endif

/* System headers the network I/O library needs */
#if APR_HAVE_SYS_TYPES_H
#include <sys/types.h>
#endif
#if APR_HAVE_SYS_UIO_H
#include <sys/uio.h>
#endif
#ifdef HAVE_SYS_SELECT_H
#include <sys/select.h>
#endif
#if APR_HAVE_ERRNO_H
#include <errno.h>
#endif
#if APR_HAVE_SYS_TIME_H
#include <sys/time.h>
#endif
#if APR_HAVE_UNISTD_H
#include <unistd.h>
#endif
#if APR_HAVE_STRING_H
#include <string.h>
#endif
#if APR_HAVE_NETINET_TCP_H
#include <netinet/tcp.h>
#endif
#if APR_HAVE_NETINET_SCTP_UIO_H
#include <netinet/sctp_uio.h>
#endif
#if APR_HAVE_NETINET_SCTP_H
#include <netinet/sctp.h>
#endif
#if APR_HAVE_NETINET_IN_H
#include <netinet/in.h>
#endif
#if APR_HAVE_ARPA_INET_H
#include <arpa/inet.h>
#endif
#if APR_HAVE_SYS_SOCKET_H
#include <sys/socket.h>
#endif
#if APR_HAVE_SYS_SOCKIO_H
#include <sys/sockio.h>
#endif
#if APR_HAVE_NETDB_H
#include <netdb.h>
#endif
#if APR_HAVE_FCNTL_H
#include <fcntl.h>
#endif
#if APR_HAVE_SYS_SENDFILE_H
#include <sys/sendfile.h>
#endif
#if APR_HAVE_SYS_IOCTL_H
#include <sys/ioctl.h>
#endif
/* End System Headers */

#ifndef HAVE_POLLIN
#define POLLIN   1
#define POLLPRI  2
#define POLLOUT  4
#define POLLERR  8
#define POLLHUP  16
#define POLLNVAL 32
#endif

typedef struct sock_userdata_t sock_userdata_t;
struct sock_userdata_t {
    sock_userdata_t *next;
    const char *key;
    void *data;
};

struct apr_socket_t {
    apr_pool_t *pool;
    int socketdes;
    int type;
    int protocol;
    apr_sockaddr_t *local_addr;
    apr_sockaddr_t *remote_addr;
    apr_interval_time_t timeout;
#ifndef HAVE_POLL
    int connected;
#endif
#if APR_HAVE_SOCKADDR_UN
    int bound;
#endif
    int local_port_unknown;
    int local_interface_unknown;
    int remote_addr_unknown;
    apr_int32_t options;
    apr_int32_t inherit;
    sock_userdata_t *userdata;
#ifndef WAITIO_USES_POLL
    /* if there is a timeout set, then this pollset is used */
    apr_pollset_t *pollset;
#endif
};

const char *apr_inet_ntop(int af, const void *src, char *dst, apr_size_t size);
int apr_inet_pton(int af, const char *src, void *dst);
void apr_sockaddr_vars_set(apr_sockaddr_t *, int, apr_port_t);

#define APR_ARCH_SOCKADDR_HELPERS 1

/* Compile-time assertion, where a declaration may be.  The predicate must
 * be a constant expression and errstring a string literal.  Without
 * _Static_assert, a typedef of an array of negative size fails the build
 * when the predicate is false, named per use (by __COUNTER__, else
 * __LINE__) so that no use clashes with another.
 */
#define APR__STATIC_ASSERT_CAT2(a, b) a##b
#define APR__STATIC_ASSERT_CAT(a, b) APR__STATIC_ASSERT_CAT2(a, b)
#if defined(__GNUC__) && (__GNUC__ > 4 || (__GNUC__ == 4 && __GNUC_MINOR__ >= 6))
/* Also before C11, quietly (-pedantic) */
#define APR__STATIC_ASSERT(predicate, errstring) \
    __extension__ _Static_assert(predicate, errstring)
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
#define APR__STATIC_ASSERT(predicate, errstring) \
    _Static_assert(predicate, errstring)
#elif defined(__has_extension)
#if __has_extension(c_static_assert)
/* clang, also before C11 */
#define APR__STATIC_ASSERT(predicate, errstring) \
    __extension__ _Static_assert(predicate, errstring)
#endif
#endif
#ifndef APR__STATIC_ASSERT
#ifdef __COUNTER__
#define APR__STATIC_ASSERT_NAME __COUNTER__
#else
#define APR__STATIC_ASSERT_NAME __LINE__
#endif
#ifdef __GNUC__
#define APR__STATIC_ASSERT(predicate, errstring) \
    typedef char APR__STATIC_ASSERT_CAT(apr__static_assert_, \
                                        APR__STATIC_ASSERT_NAME) \
        [(predicate) && sizeof("" errstring) ? 1 : -1] \
        __attribute__((unused))
#else
#define APR__STATIC_ASSERT(predicate, errstring) \
    typedef char APR__STATIC_ASSERT_CAT(apr__static_assert_, \
                                        APR__STATIC_ASSERT_NAME) \
        [(predicate) && sizeof("" errstring) ? 1 : -1]
#endif
#endif

/* An AF_UNIX address is its path in sun_path, up to its NUL.  The helpers
 * below read and set it so, whatever the salen and ipaddr_len of an address
 * made by the caller say, and write nothing into the caller's addresses.
 * A path may fill sun_path with no NUL: the union has room for one right
 * past it (sockaddr_storage) where APR_SOCKADDR_UN_NUL_ROOM, which the
 * helpers read and write there, else such a path ends at the end of
 * sun_path.
 */
#if APR_HAVE_SOCKADDR_UN
#define APR_SOCKADDR_UN_NUL_ROOM \
    (sizeof(((apr_sockaddr_t *)0)->sa) > sizeof(struct sockaddr_un))

#if APR_HAVE_SA_STORAGE
/* The room for the NUL past sun_path of a path filling it comes from the
 * union's sockaddr_storage, which apr__sockaddr_unix_pathlen() reads past
 * sun_path, and apr__sockaddr_unix_set() and apr__sockaddr_assign() write
 */
APR__STATIC_ASSERT(APR_SOCKADDR_UN_NUL_ROOM,
                   "no room for a NUL past sun_path in apr_sockaddr_t");
#endif

/* The length of an AF_UNIX address's path, up to its NUL (or the end of
 * sun_path, a NUL just past it being read where the union has room for it)
 */
static APR_INLINE apr_size_t apr__sockaddr_unix_pathlen(const apr_sockaddr_t *sa)
{
    const char *path = sa->sa.unx.sun_path;
    apr_size_t max = sizeof(sa->sa.unx.sun_path);
    const char *nul;

    if (APR_SOCKADDR_UN_NUL_ROOM) {
        max++;
    }
    nul = memchr(path, '\0', max);
    return nul ? (apr_size_t)(nul - path) : sizeof(sa->sa.unx.sun_path);
}
#endif

/* Set up an AF_UNIX address from its first len bytes: the system's length
 * when the system filled it, or sizeof(struct sockaddr_un) for a path that
 * is already NUL-terminated.
 *
 * The path ends at its first NUL within len, else at len (at most the end
 * of sun_path).  A NUL is written right after it, inside sun_path or just
 * past it (where the union has room).  salen is then the path's offset
 * plus its length, as SUN_LEN() gives, and ipaddr_ptr, ipaddr_len and
 * addr_str_len describe the path.  An unnamed address (len up to the
 * path's offset) gets an empty path.  Nothing else is written.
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
        if (n < sizeof(sa->sa.unx.sun_path) || APR_SOCKADDR_UN_NUL_ROOM) {
            path[n] = '\0';
        }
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

/* The length of sa's address, to give the system or to copy, from the
 * address itself (salen may be wrong in a caller's apr_sockaddr_t): an IP
 * family's own size, an AF_UNIX path's (up to its NUL or the end of
 * sun_path), salen within the union for another family.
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
        return (apr_socklen_t)(APR_OFFSETOF(struct sockaddr_un, sun_path)
                               + apr__sockaddr_unix_pathlen(sa));
#endif
    default:
        return ((apr_size_t)sa->salen < sizeof(sa->sa))
               ? sa->salen : (apr_socklen_t)sizeof(sa->sa);
    }
}

/* Whether from, filled by recvfrom() on sock, is an unnamed AF_UNIX sender's
 * (no address, or its family only), the family being set then
 */
static APR_INLINE int apr__sockaddr_unix_unnamed(apr_sockaddr_t *from,
                                                 const apr_socket_t *sock)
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

/* *dst = *src, not reading past src's address: the fields before sa and
 * the address (an AF_UNIX path, NUL-terminated in dst where it has room
 * for it) go at once.  The caller then completes dst with
 * apr_sockaddr_vars_set().
 */
static APR_INLINE void apr__sockaddr_assign(apr_sockaddr_t *dst,
                                            const apr_sockaddr_t *src)
{
    apr_size_t len = apr__sockaddr_len(src);

    memcpy(dst, src, APR_OFFSETOF(apr_sockaddr_t, sa) + len);
#if APR_HAVE_SOCKADDR_UN
    if (src->family == APR_UNIX
        && (len < sizeof(dst->sa) || APR_SOCKADDR_UN_NUL_ROOM)) {
        /* src's path may fill sun_path with no NUL */
        ((char *)&dst->sa)[len] = '\0';
    }
#endif
}

/* Zero the bytes past the address in sa, one of a socket's own (set by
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
    if (len < sizeof(sa->sa)) {
        memset((char *)&sa->sa + len, 0, sizeof(sa->sa) - len);
    }
}

/* sa, an address of a socket from apr_os_sock_make(), takes the system's at
 * os, given with no length: that of the socket's family (a whole sockaddr_un
 * for AF_UNIX, its path ending at a NUL)
 */
static APR_INLINE void apr__sockaddr_os_set(apr_sockaddr_t *sa,
                                            const struct sockaddr *os)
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

#define apr_is_option_set(skt, option)  \
    (((skt)->options & (option)) == (option))

#define apr_set_option(skt, option, on) \
    do {                                 \
        if (on)                          \
            (skt)->options |= (option);         \
        else                             \
            (skt)->options &= ~(option);        \
    } while (0)

#endif  /* ! NETWORK_IO_H */

