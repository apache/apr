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
#define APR_WANT_STRFUNC
#include "apr_want.h"           /* strcmp() */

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

/* The system may fill an AF_UNIX address's sun_path up, without a NUL:
 * NUL-terminate it just past, in the room the address's union has there
 * (sockaddr_storage), so that sun_path can be read as a string
 */
static APR_INLINE void apr__sockaddr_unix_terminate(apr_sockaddr_t *sa)
{
#if APR_HAVE_SOCKADDR_UN
    APR_STATIC_ASSERT(sizeof(sa->sa) > sizeof(struct sockaddr_un),
                      "no room for a NUL past sun_path in apr_sockaddr_t");

    if (sa->sa.unx.sun_family == AF_UNIX) {
        ((char *)&sa->sa)[APR_OFFSETOF(struct sockaddr_un, sun_path) +
                          sizeof(sa->sa.unx.sun_path)] = '\0';
    }
#else
    (void)sa;
#endif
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
        *dst = *src;
    }
    dst->pool = pool;
    dst->next = NULL;
    dst->hostname = apr__sockaddr_copy_name(hostname, src->hostname, pool);
    dst->servname = apr__sockaddr_copy_name(servname, src->servname, pool);
    apr_sockaddr_vars_set(dst, dst->family, dst->port);
}

#endif /* APR_NETWORK_IO_INTERNAL_H */
