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

#include "testutil.h"
#include "testsock.h"
#include "apr_thread_proc.h"
#include "apr_network_io.h"
#include "apr_errno.h"
#include "apr_general.h"
#include "apr_lib.h"
#include "apr_strings.h"
#include "apr_poll.h"
#include "apr_portable.h"
#define APR_WANT_BYTEFUNC
#include "apr_want.h"
#if APR_HAVE_UNISTD_H
#include <unistd.h>
#endif
#if APR_HAVE_NETDB_H
#include <netdb.h> /* NI_NUMERICHOST */
#endif

#define UNIX_SOCKET_NAME    "/tmp/apr-socket"
#define IPV4_SOCKET_NAME    "127.0.0.1"
static char *socket_name = NULL;
static int   socket_type = APR_INET;
/* The port setup_socket() got (0 for an AF_UNIX socket) */
static apr_port_t socket_port = 0;

static apr_status_t launch_child(abts_case *tc, apr_proc_t *proc,
                                 const char *arg1, apr_pool_t *p)
{
    apr_procattr_t *procattr;
    const char *args[6];
    apr_status_t rv;

    rv = apr_procattr_create(&procattr, p);
    APR_ASSERT_SUCCESS(tc, "Couldn't create procattr", rv);

    rv = apr_procattr_io_set(procattr, APR_NO_PIPE, APR_NO_PIPE,
            APR_NO_PIPE);
    APR_ASSERT_SUCCESS(tc, "Couldn't set io in procattr", rv);

    rv = apr_procattr_error_check_set(procattr, 1);
    APR_ASSERT_SUCCESS(tc, "Couldn't set error check in procattr", rv);

    rv = apr_procattr_cmdtype_set(procattr, APR_PROGRAM_ENV);
    APR_ASSERT_SUCCESS(tc, "Couldn't set copy environment", rv);

    args[0] = "sockchild" EXTENSION;
    args[1] = arg1;
    args[2] = socket_name;
    args[3] = apr_itoa(p, socket_port);
    args[4] = socket_type == APR_UNIX ? "unix" : NULL;
    args[5] = NULL;
    rv = apr_proc_create(proc, TESTBINPATH "sockchild" EXTENSION, args, NULL,
                         procattr, p);
    APR_ASSERT_SUCCESS(tc, "Couldn't launch program", rv);
    return rv;
}

static int wait_child(abts_case *tc, apr_proc_t *proc)
{
    int exitcode;
    apr_exit_why_e why;

    ABTS_ASSERT(tc, "Error waiting for child process",
            apr_proc_wait(proc, &exitcode, &why, APR_WAIT) == APR_CHILD_DONE);

    ABTS_ASSERT(tc, "child terminated normally", why == APR_PROC_EXIT);
    return exitcode;
}

static void test_addr_info(abts_case *tc, void *data)
{
    apr_status_t rv;
    apr_sockaddr_t *sa;
    int rc;

    rv = apr_sockaddr_info_get(&sa, NULL, APR_UNSPEC, 80, 0, p);
    APR_ASSERT_SUCCESS(tc, "Problem generating sockaddr", rv);

    rc = apr_sockaddr_is_wildcard(sa);
    ABTS_INT_NEQUAL(tc, 0, rc);

    rv = apr_sockaddr_info_get(&sa, "127.0.0.1", APR_UNSPEC, 80, 0, p);
    APR_ASSERT_SUCCESS(tc, "Problem generating sockaddr", rv);
    ABTS_STR_EQUAL(tc, "127.0.0.1", sa->hostname);

    rc = apr_sockaddr_is_wildcard(sa);
    ABTS_INT_EQUAL(tc, 0, rc);

    rv = apr_sockaddr_info_get(&sa, "127.0.0.1", APR_UNSPEC, 0, 0, p);
    APR_ASSERT_SUCCESS(tc, "Problem generating sockaddr", rv);
    ABTS_STR_EQUAL(tc, "127.0.0.1", sa->hostname);
    ABTS_INT_EQUAL(tc, 0, sa->port);
    ABTS_INT_EQUAL(tc, 0, ntohs(sa->sa.sin.sin_port));
}

/* Which host names apr_sockaddr_info_get() takes for AF_UNIX paths, with
 * APR_UNSPEC or APR_UNIX: absolute ones, never UNC ones on Windows
 */
static void test_addr_unix_path(abts_case *tc, void *data)
{
#if APR_HAVE_SOCKADDR_UN
    static const char *const paths[] = {
        "/x",
#ifdef WIN32
        "\\x", "C:\\x", "c:/x",
#endif
    };
    static const char *const others[] = {
        "a:b::1", "localhost", "x.sock", "run/x.sock",
#ifdef WIN32
        "\\\\server\\share", "//server/share", "/\\server/share",
        "\\/server\\share", "\\\\?\\C:\\x", "\\\\.\\pipe\\x", "C:x",
        "\\??\\UNC\\server\\share\\x", "\\??\\C:\\x",
#endif
    };
    apr_sockaddr_t *sa;
    apr_status_t rv;
    int i;

    for (i = 0; i < (int)(sizeof(paths) / sizeof(paths[0])); i++) {
        rv = apr_sockaddr_info_get(&sa, paths[i], APR_UNSPEC, 0, 0, p);
        APR_ASSERT_SUCCESS(tc, paths[i], rv);
        if (rv == APR_SUCCESS) {
            ABTS_INT_EQUAL(tc, APR_UNIX, sa->family);
        }
        rv = apr_sockaddr_info_get(&sa, paths[i], APR_UNIX, 0, 0, p);
        APR_ASSERT_SUCCESS(tc, paths[i], rv);
    }
    for (i = 0; i < (int)(sizeof(others) / sizeof(others[0])); i++) {
        rv = apr_sockaddr_info_get(&sa, others[i], APR_UNSPEC, 0, 0, p);
        ABTS_ASSERT(tc, others[i], rv != APR_SUCCESS || sa->family != APR_UNIX);
        rv = apr_sockaddr_info_get(&sa, others[i], APR_UNIX, 0, 0, p);
        ABTS_INT_EQUAL(tc, APR_EINVAL, rv);
    }
    rv = apr_sockaddr_info_get(&sa, NULL, APR_UNIX, 0, 0, p);
    ABTS_INT_EQUAL(tc, APR_EINVAL, rv);
#else
    ABTS_NOT_IMPL(tc, "AF_UNIX addresses");
#endif
}

/* Parse a numeric address which must be valid, and check every field */
static void check_parse(abts_case *tc, const char *addr, apr_int32_t family,
                        apr_port_t port, apr_int32_t flags,
                        apr_int32_t exp_family, const char *exp_ip)
{
    apr_sockaddr_t *sa, *sa2;
    const char *name = addr;
    char *ip;
    apr_status_t rv;

    rv = apr_sockaddr_parse(&sa, addr, family, port, flags, p);
    APR_ASSERT_SUCCESS(tc, addr, rv);
    if (rv != APR_SUCCESS) {
        return;
    }

    if (*addr == '[') {
        name = apr_pstrmemdup(p, addr + 1, strlen(addr) - 2);
    }
    ABTS_STR_EQUAL(tc, name, sa->hostname);
    ABTS_PTR_EQUAL(tc, p, sa->pool);
    ABTS_PTR_EQUAL(tc, NULL, sa->next);
    ABTS_INT_EQUAL(tc, exp_family, sa->family);
    ABTS_INT_EQUAL(tc, exp_family, sa->sa.sin.sin_family);
    ABTS_INT_EQUAL(tc, port, sa->port);
    ABTS_INT_EQUAL(tc, port, ntohs(sa->sa.sin.sin_port));
    if (exp_family == APR_INET) {
        ABTS_PTR_EQUAL(tc, &sa->sa.sin.sin_addr, sa->ipaddr_ptr);
        ABTS_INT_EQUAL(tc, sizeof(struct sockaddr_in), sa->salen);
    }
#if APR_HAVE_IPV6
    else {
        ABTS_PTR_EQUAL(tc, &sa->sa.sin6.sin6_addr, sa->ipaddr_ptr);
        ABTS_INT_EQUAL(tc, sizeof(struct sockaddr_in6), sa->salen);
    }
#endif

    rv = apr_sockaddr_ip_get(&ip, sa);
    APR_ASSERT_SUCCESS(tc, "get IP address", rv);
    ABTS_STR_EQUAL(tc, exp_ip, ip);

    /* What APR makes of the address can be parsed again */
    rv = apr_sockaddr_parse(&sa2, ip, APR_UNSPEC, port, APR_SOCKADDR_ZONE, p);
    APR_ASSERT_SUCCESS(tc, ip, rv);
    if (rv == APR_SUCCESS) {
        ABTS_INT_NEQUAL(tc, 0, apr_sockaddr_equal(sa, sa2));
    }
}

static void check_parse_fails(abts_case *tc, const char *addr,
                              apr_int32_t family, apr_int32_t flags,
                              apr_status_t expected)
{
    apr_sockaddr_t dummy, *sa = &dummy;
    apr_status_t rv;

    rv = apr_sockaddr_parse(&sa, addr, family, 80, flags, p);
    ABTS_ASSERT(tc, apr_psprintf(p, "'%s' with family %d, flags %d: got %d, "
                                 "expected %d", addr ? addr : "(null)",
                                 (int)family, (int)flags, rv, expected),
                rv == expected);
    ABTS_PTR_EQUAL(tc, NULL, sa);
}

static void test_addr_parse(abts_case *tc, void *data)
{
    /* Never valid, whatever the family and flags */
    static const char *const invalid[] = {
        "", " ", "localhost", "example.com", "/x", "80", "*",
        "203.0.113", "203.0.113.", "203.0.113.7.1", "203.0.113.256",
        "203.0.113.7 ", " 203.0.113.7", "203.0.113.7:80", "203.0.113.7/32",
        "0x7f.0.0.1", "010.0.0.1", "127.0.0.01", "127.0.00.1",
        "[", "]", "[]", "[203.0.113.7]", "203.0.113.7%1", "%1", "%",
        ":", ":::", "::1::", "1:2:3:4:5:6:7", "1:2:3:4:5:6:7:8:9",
        "12345::", "00001::", "::g", "::1 ", "::1/128",
        "1:2:3:4:5:6:7:8:", "1::2:", ":1::2", "1:2:3:4::5:6:7:8",
        "1:2:3:4:5:6::1.2.3.4", "::ffff:1.2.3", "::ffff:01.2.3.4",
        "[::1", "::1]", "[[::1]]", "[::1]:80", "[::1] ", "[::1]%1",
        "::1%", "::1%1", "fe80::1%", "[fe80::1%]", "::ffff:1.2.3.4%1",
    };
    char longaddr[1024];
    apr_size_t i;

    check_parse(tc, "127.0.0.1", APR_UNSPEC, 80, 0, APR_INET, "127.0.0.1");
    check_parse(tc, "127.0.0.1", APR_INET, 0, 0, APR_INET, "127.0.0.1");
    check_parse(tc, "0.0.0.0", APR_INET, 65535, 0, APR_INET, "0.0.0.0");
    check_parse(tc, "255.255.255.255", APR_UNSPEC, 80,
                APR_SOCKADDR_NO_BRACKETS | APR_SOCKADDR_UNMAP_V4
                | APR_SOCKADDR_ZONE, APR_INET, "255.255.255.255");

    for (i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        check_parse_fails(tc, invalid[i], APR_UNSPEC, 0, APR_EBADIP);
        check_parse_fails(tc, invalid[i], APR_INET, 0, APR_EBADIP);
#if APR_HAVE_IPV6
        check_parse_fails(tc, invalid[i], APR_INET6, 0, APR_EBADIP);
        /* apr_sockaddr_zone_set() is not implemented everywhere */
        if (strncmp(invalid[i], "::1%1", 5) != 0) {
            check_parse_fails(tc, invalid[i], APR_UNSPEC,
                              APR_SOCKADDR_UNMAP_V4 | APR_SOCKADDR_ZONE,
                              APR_EBADIP);
        }
#endif
    }

    memset(longaddr, '1', sizeof(longaddr) - 1);
    longaddr[sizeof(longaddr) - 1] = '\0';
    check_parse_fails(tc, longaddr, APR_UNSPEC, 0, APR_EBADIP);

    check_parse_fails(tc, NULL, APR_UNSPEC, 0, APR_EINVAL);
#if APR_HAVE_SOCKADDR_UN
    {
        apr_sockaddr_t *sa, *sa2;
        apr_status_t rv;

        rv = apr_sockaddr_parse(&sa, "/x", APR_UNIX, 80, 0, p);
        APR_ASSERT_SUCCESS(tc, "parse AF_UNIX path", rv);
        rv = apr_sockaddr_info_get(&sa2, "/x", APR_UNIX, 80, 0, p);
        APR_ASSERT_SUCCESS(tc, "get AF_UNIX address", rv);
        ABTS_INT_EQUAL(tc, APR_UNIX, sa->family);
        ABTS_STR_EQUAL(tc, "/x", sa->hostname);
        ABTS_STR_EQUAL(tc, "/x", sa->sa.unx.sun_path);
        ABTS_INT_EQUAL(tc, sa2->salen, sa->salen);
        ABTS_INT_NEQUAL(tc, 0, apr_sockaddr_equal(sa, sa2));

        check_parse_fails(tc, "127.0.0.1", APR_UNIX, 0, APR_EINVAL);
        check_parse_fails(tc, "", APR_UNIX, 0, APR_EINVAL);
        check_parse_fails(tc, "run/x.sock", APR_UNIX, 0, APR_EINVAL);
        check_parse_fails(tc, NULL, APR_UNIX, 0, APR_EINVAL);
        check_parse_fails(tc, "/x", APR_UNIX, APR_SOCKADDR_UNMAP_V4,
                          APR_EINVAL);
        check_parse_fails(tc, apr_pstrcat(p, "/", longaddr, NULL), APR_UNIX,
                          0, APR_ENAMETOOLONG);
    }
#else
    check_parse_fails(tc, "/x", APR_UNIX, 0, APR_ENOTIMPL);
#endif
    check_parse_fails(tc, "127.0.0.1", -1, 0, APR_EINVAL);
    check_parse_fails(tc, "127.0.0.1", APR_UNSPEC, APR_IPV4_ADDR_OK,
                      APR_EINVAL);
    check_parse_fails(tc, "127.0.0.1", APR_UNSPEC, 0x1000, APR_EINVAL);
    check_parse_fails(tc, "127.0.0.1", APR_INET, APR_SOCKADDR_UNMAP_V4,
                      APR_EINVAL);

#if APR_HAVE_IPV6
    check_parse(tc, "::1", APR_UNSPEC, 80, 0, APR_INET6, "::1");
    check_parse(tc, "::", APR_INET6, 0, 0, APR_INET6, "::");
    check_parse(tc, "[::1]", APR_UNSPEC, 80, 0, APR_INET6, "::1");
    check_parse(tc, "[2001:DB8::7]", APR_INET6, 80, 0, APR_INET6,
                "2001:db8::7");
    check_parse(tc, "2001:0db8:0:0:0:0:0:0007", APR_UNSPEC, 80,
                APR_SOCKADDR_NO_BRACKETS, APR_INET6, "2001:db8::7");
    check_parse(tc, "1:2:3:4:5:6:7:8", APR_UNSPEC, 80, 0, APR_INET6,
                "1:2:3:4:5:6:7:8");
    check_parse(tc, "1:2:3:4:5:6:1.2.3.4", APR_UNSPEC, 80, 0, APR_INET6,
                "1:2:3:4:5:6:102:304");

    check_parse_fails(tc, "[::1]", APR_UNSPEC, APR_SOCKADDR_NO_BRACKETS,
                      APR_EBADIP);
    check_parse_fails(tc, "[::1]", APR_INET, 0, APR_EBADIP);
    check_parse_fails(tc, "::1", APR_INET, 0, APR_EBADIP);
    check_parse_fails(tc, "127.0.0.1", APR_INET6, 0, APR_EBADIP);
    check_parse_fails(tc, "::1", APR_INET6, APR_SOCKADDR_UNMAP_V4,
                      APR_EINVAL);

    /* apr_sockaddr_ip_get() drops the "::ffff:" in either case */
    check_parse(tc, "::ffff:203.0.113.7", APR_UNSPEC, 80, 0, APR_INET6,
                "203.0.113.7");
    check_parse(tc, "::ffff:203.0.113.7", APR_UNSPEC, 80,
                APR_SOCKADDR_UNMAP_V4, APR_INET, "203.0.113.7");
    check_parse(tc, "[::ffff:cb00:7107]", APR_UNSPEC, 80,
                APR_SOCKADDR_UNMAP_V4, APR_INET, "203.0.113.7");
    check_parse(tc, "::1", APR_UNSPEC, 80, APR_SOCKADDR_UNMAP_V4, APR_INET6,
                "::1");

    check_parse_fails(tc, "fe80::1%1", APR_UNSPEC, 0, APR_EBADIP);
    check_parse(tc, "fe80::1", APR_UNSPEC, 80, APR_SOCKADDR_ZONE, APR_INET6,
                "fe80::1");
#else
    check_parse_fails(tc, "::1", APR_UNSPEC, 0, APR_EBADIP);
    check_parse_fails(tc, "[::1]", APR_UNSPEC, 0, APR_EBADIP);
#endif
}

static void test_addr_copy(abts_case *tc, void *data)
{
    apr_status_t rv;
    apr_sockaddr_t *sa1, *sa2;
    int rc;
    const char *hosts[] = {
        "127.0.0.1",
#if APR_HAVE_IPV6
        "::1",
#endif
        NULL
    }, **host = hosts;

    /* Loop up to and including NULL */
    do {
        rv = apr_sockaddr_info_get(&sa1, *host, APR_UNSPEC, 80, 0, p);
        APR_ASSERT_SUCCESS(tc, "Problem generating sockaddr", rv);

        rv = apr_sockaddr_info_copy(&sa2, sa1, p);
        APR_ASSERT_SUCCESS(tc, "Problem copying sockaddr", rv);

        ABTS_PTR_NOTNULL(tc, sa1);
        do {
            ABTS_PTR_NOTNULL(tc, sa2);

            rc = apr_sockaddr_equal(sa2, sa1);
            ABTS_INT_NEQUAL(tc, 0, rc);
            ABTS_INT_EQUAL(tc, 80, sa1->port);
            ABTS_INT_EQUAL(tc, sa2->port, sa1->port);
            ABTS_INT_EQUAL(tc, 80, ntohs(sa1->sa.sin.sin_port));
            ABTS_INT_EQUAL(tc, ntohs(sa2->sa.sin.sin_port), ntohs(sa1->sa.sin.sin_port));

            if (*host) {
                ABTS_PTR_NOTNULL(tc, sa1->hostname);
                ABTS_PTR_NOTNULL(tc, sa2->hostname);
                ABTS_STR_EQUAL(tc, *host, sa1->hostname);
                ABTS_STR_EQUAL(tc, sa1->hostname, sa2->hostname);
                ABTS_TRUE(tc, sa1->hostname != sa2->hostname);
            }
            else {
                ABTS_PTR_EQUAL(tc, NULL, sa1->hostname);
                ABTS_PTR_EQUAL(tc, NULL, sa2->hostname);
            }

        } while ((sa2 = sa2->next, sa1 = sa1->next));
        ABTS_PTR_EQUAL(tc, NULL, sa2);

    } while (*host++);
}

static void test_serv_by_name(abts_case *tc, void *data)
{
    apr_status_t rv;
    apr_sockaddr_t *sa;

    rv = apr_sockaddr_info_get(&sa, NULL, APR_UNSPEC, 0, 0, p);
    APR_ASSERT_SUCCESS(tc, "Problem generating sockaddr", rv);

    rv = apr_getservbyname(sa, "ftp");
    APR_ASSERT_SUCCESS(tc, "Problem getting ftp service", rv);
    ABTS_INT_EQUAL(tc, 21, sa->port);

    rv = apr_getservbyname(sa, "complete_and_utter_rubbish");
    APR_ASSERT_SUCCESS(tc, "Problem getting non-existent service", !rv);

    rv = apr_getservbyname(sa, "telnet");
    APR_ASSERT_SUCCESS(tc, "Problem getting telnet service", rv);
    ABTS_INT_EQUAL(tc, 23, sa->port);
}

static apr_socket_t *setup_socket(abts_case *tc)
{
    apr_status_t rv;
    apr_sockaddr_t *sa;
    apr_socket_t *sock;

    /* Port 0: a fixed one could be taken by another socket's ephemeral
     * port, which REUSEADDR doesn't get around
     */
    rv = apr_sockaddr_info_get(&sa, socket_name, socket_type, 0, 0, p);
    APR_ASSERT_SUCCESS(tc, "Problem generating sockaddr", rv);

    rv = apr_socket_create(&sock, sa->family, SOCK_STREAM, APR_PROTO_TCP, p);
    APR_ASSERT_SUCCESS(tc, "Problem creating socket", rv);

    rv = apr_socket_opt_set(sock, APR_SO_REUSEADDR, 1);
    APR_ASSERT_SUCCESS(tc, "Could not set REUSEADDR on socket", rv);

    rv = apr_socket_bind(sock, sa);
    APR_ASSERT_SUCCESS(tc, "Problem binding to port", rv);
    if (rv) return NULL;

    rv = apr_socket_listen(sock, 5);
    APR_ASSERT_SUCCESS(tc, "Problem listening on socket", rv);

    rv = apr_socket_addr_get(&sa, APR_LOCAL, sock);
    APR_ASSERT_SUCCESS(tc, "Problem getting the socket's address", rv);
    socket_port = sa->port;

    return sock;
}

static void test_create_bind_listen(abts_case *tc, void *data)
{
    apr_status_t rv;
    apr_socket_t *sock = setup_socket(tc);

    if (!sock) return;

    rv = apr_socket_close(sock);
    APR_ASSERT_SUCCESS(tc, "Problem closing socket", rv);
}

static void test_send(abts_case *tc, void *data)
{
    apr_status_t rv;
    apr_socket_t *sock;
    apr_socket_t *sock2;
    apr_proc_t proc;
    int protocol;
    apr_size_t length;

    sock = setup_socket(tc);
    if (!sock) return;

    if (launch_child(tc, &proc, "read", p) != APR_SUCCESS) {
        apr_socket_close(sock);
        return;
    }

    rv = apr_socket_accept(&sock2, sock, p);
    APR_ASSERT_SUCCESS(tc, "Problem with receiving connection", rv);

    apr_socket_protocol_get(sock2, &protocol);
    ABTS_INT_EQUAL(tc, APR_PROTO_TCP, protocol);

    length = strlen(DATASTR);
    apr_socket_send(sock2, DATASTR, &length);

    /* Make sure that the client received the data we sent */
    ABTS_SIZE_EQUAL(tc, strlen(DATASTR), wait_child(tc, &proc));

    rv = apr_socket_close(sock2);
    APR_ASSERT_SUCCESS(tc, "Problem closing connected socket", rv);
    rv = apr_socket_close(sock);
    APR_ASSERT_SUCCESS(tc, "Problem closing socket", rv);
}

static void test_recv(abts_case *tc, void *data)
{
    apr_status_t rv;
    apr_socket_t *sock;
    apr_socket_t *sock2;
    apr_proc_t proc;
    int protocol;
    apr_size_t length = STRLEN;
    char datastr[STRLEN];

    sock = setup_socket(tc);
    if (!sock) return;

    if (launch_child(tc, &proc, "write", p) != APR_SUCCESS) {
        apr_socket_close(sock);
        return;
    }

    rv = apr_socket_accept(&sock2, sock, p);
    APR_ASSERT_SUCCESS(tc, "Problem with receiving connection", rv);

    apr_socket_protocol_get(sock2, &protocol);
    ABTS_INT_EQUAL(tc, APR_PROTO_TCP, protocol);

    memset(datastr, 0, STRLEN);
    apr_socket_recv(sock2, datastr, &length);

    /* Make sure that the server received the data we sent */
    ABTS_STR_EQUAL(tc, DATASTR, datastr);
    ABTS_SIZE_EQUAL(tc, strlen(datastr), wait_child(tc, &proc));

    rv = apr_socket_close(sock2);
    APR_ASSERT_SUCCESS(tc, "Problem closing connected socket", rv);
    rv = apr_socket_close(sock);
    APR_ASSERT_SUCCESS(tc, "Problem closing socket", rv);
}

static void test_atreadeof(abts_case *tc, void *data)
{
    apr_status_t rv;
    apr_socket_t *sock;
    apr_socket_t *sock2;
    apr_proc_t proc;
    apr_size_t length = STRLEN;
    char datastr[STRLEN];
    int atreadeof = -1;

    sock = setup_socket(tc);
    if (!sock) return;

    if (launch_child(tc, &proc, "write", p) != APR_SUCCESS) {
        apr_socket_close(sock);
        return;
    }

    rv = apr_socket_accept(&sock2, sock, p);
    APR_ASSERT_SUCCESS(tc, "Problem with receiving connection", rv);

    /* Check that the remote socket is still open */
    rv = apr_socket_atreadeof(sock2, &atreadeof);
    APR_ASSERT_SUCCESS(tc, "Determine whether at EOF, #1", rv);
    ABTS_INT_EQUAL(tc, 0, atreadeof);

    memset(datastr, 0, STRLEN);
    apr_socket_recv(sock2, datastr, &length);

    /* Make sure that the server received the data we sent */
    ABTS_STR_EQUAL(tc, DATASTR, datastr);
    ABTS_SIZE_EQUAL(tc, strlen(datastr), wait_child(tc, &proc));

    /* The child is dead, so should be the remote socket */
    rv = apr_socket_atreadeof(sock2, &atreadeof);
    APR_ASSERT_SUCCESS(tc, "Determine whether at EOF, #2", rv);
    ABTS_INT_EQUAL(tc, 1, atreadeof);

    rv = apr_socket_close(sock2);
    APR_ASSERT_SUCCESS(tc, "Problem closing connected socket", rv);

    if (launch_child(tc, &proc, "close", p) != APR_SUCCESS) {
        apr_socket_close(sock);
        return;
    }

    rv = apr_socket_accept(&sock2, sock, p);
    APR_ASSERT_SUCCESS(tc, "Problem with receiving connection", rv);

    /* The child closed the socket as soon as it could... */
    rv = apr_socket_atreadeof(sock2, &atreadeof);
    APR_ASSERT_SUCCESS(tc, "Determine whether at EOF, #3", rv);
    if (!atreadeof) { /* ... but perhaps not yet; wait a moment */
        apr_sleep(apr_time_from_msec(5));
        rv = apr_socket_atreadeof(sock2, &atreadeof);
        APR_ASSERT_SUCCESS(tc, "Determine whether at EOF, #4", rv);
    }
    ABTS_INT_EQUAL(tc, 1, atreadeof);
    wait_child(tc, &proc);

    rv = apr_socket_close(sock2);
    APR_ASSERT_SUCCESS(tc, "Problem closing connected socket", rv);

    rv = apr_socket_close(sock);
    APR_ASSERT_SUCCESS(tc, "Problem closing socket", rv);
}

static void test_timeout(abts_case *tc, void *data)
{
    apr_status_t rv;
    apr_socket_t *sock;
    apr_socket_t *sock2;
    apr_proc_t proc;
    int protocol;
    int exit;

    sock = setup_socket(tc);
    if (!sock) return;

    if (launch_child(tc, &proc, "read", p) != APR_SUCCESS) {
        apr_socket_close(sock);
        return;
    }

    rv = apr_socket_accept(&sock2, sock, p);
    APR_ASSERT_SUCCESS(tc, "Problem with receiving connection", rv);

    apr_socket_protocol_get(sock2, &protocol);
    ABTS_INT_EQUAL(tc, APR_PROTO_TCP, protocol);

    exit = wait_child(tc, &proc);
    ABTS_INT_EQUAL(tc, SOCKET_TIMEOUT, exit);

    /* We didn't write any data, so make sure the child program returns
     * an error.
     */
    rv = apr_socket_close(sock2);
    APR_ASSERT_SUCCESS(tc, "Problem closing connected socket", rv);
    rv = apr_socket_close(sock);
    APR_ASSERT_SUCCESS(tc, "Problem closing socket", rv);
}

static void test_print_addr(abts_case *tc, void *data)
{
    apr_sockaddr_t *sa;
    apr_status_t rv;
    char *s;

    rv = apr_sockaddr_info_get(&sa, "0.0.0.0", APR_INET, 80, 0, p);
    APR_ASSERT_SUCCESS(tc, "Problem generating sockaddr", rv);

    s = apr_psprintf(p, "foo %pI bar", sa);

    ABTS_STR_EQUAL(tc, "foo 0.0.0.0:80 bar", s);

#if APR_HAVE_IPV6
    rv = apr_sockaddr_info_get(&sa, "::ffff:0.0.0.0", APR_INET6, 80, 0, p);
    APR_ASSERT_SUCCESS(tc, "Problem generating sockaddr", rv);
    if (rv == APR_SUCCESS)
        ABTS_TRUE(tc, sa != NULL);
    if (rv == APR_SUCCESS && sa) {
        /* sa should now be a v4-mapped IPv6 address. */
        char buf[128];
        int rc;

        rc = apr_sockaddr_is_wildcard(sa);
        ABTS_INT_NEQUAL(tc, 0, rc);

        memset(buf, 'z', sizeof buf);

        APR_ASSERT_SUCCESS(tc, "could not get IP address",
                           apr_sockaddr_ip_getbuf(buf, 22, sa));

        ABTS_STR_EQUAL(tc, "0.0.0.0", buf);
    }
#endif
}

static void test_get_addr(abts_case *tc, void *data)
{
    apr_status_t rv;
    apr_socket_t *ld, *sd, *cd;
    apr_sockaddr_t *sa, *ca;
    apr_pool_t *subp;
    char *a, *b;

    APR_ASSERT_SUCCESS(tc, "create subpool", apr_pool_create(&subp, p));

    ld = setup_socket(tc);
    if (!ld) return;

    APR_ASSERT_SUCCESS(tc,
                       "get local address of bound socket",
                       apr_socket_addr_get(&sa, APR_LOCAL, ld));

    rv = apr_socket_create(&cd, sa->family, SOCK_STREAM,
                           APR_PROTO_TCP, subp);
    APR_ASSERT_SUCCESS(tc, "create client socket", rv);

    APR_ASSERT_SUCCESS(tc, "enable non-block mode",
                       apr_socket_timeout_set(cd, 0));

    /* It is valid for a connect() on a non-blocking socket to succeed
     * (if the connection can be established synchronously), but if it
     * does, this test cannot proceed.  */
    rv = apr_socket_connect(cd, sa);
    if (rv == APR_SUCCESS) {
        apr_socket_close(ld);
        apr_socket_close(cd);
        ABTS_SKIP(tc, data, "Cannot test if connect() completes "
                  "synchronously");
        return;
    }

    if (!APR_STATUS_IS_EINPROGRESS(rv)) {
        apr_socket_close(ld);
        apr_socket_close(cd);
        APR_ASSERT_SUCCESS(tc, "connect to listener", rv);
        return;
    }

    APR_ASSERT_SUCCESS(tc, "accept connection",
                       apr_socket_accept(&sd, ld, subp));

    {
        /* wait for writability */
        apr_pollfd_t pfd;
        int n;

        pfd.p = p;
        pfd.desc_type = APR_POLL_SOCKET;
        pfd.reqevents = APR_POLLOUT|APR_POLLHUP;
        pfd.desc.s = cd;
        pfd.client_data = NULL;

        APR_ASSERT_SUCCESS(tc, "poll for connect completion",
                           apr_poll(&pfd, 1, &n, 5 * APR_USEC_PER_SEC));

    }

    APR_ASSERT_SUCCESS(tc, "get local address of server socket",
                       apr_socket_addr_get(&sa, APR_LOCAL, sd));
    APR_ASSERT_SUCCESS(tc, "get remote address of client socket",
                       apr_socket_addr_get(&ca, APR_REMOTE, cd));

    /* Test that the pool of the returned sockaddr objects exactly
     * match the socket. */
    ABTS_PTR_EQUAL(tc, subp, sa->pool);
    ABTS_PTR_EQUAL(tc, subp, ca->pool);

    /* Check equivalence. */
    a = apr_psprintf(p, "%pI fam=%d", sa, sa->family);
    b = apr_psprintf(p, "%pI fam=%d", ca, ca->family);
    ABTS_STR_EQUAL(tc, a, b);

    /* Check pool of returned sockaddr, as above. */
    APR_ASSERT_SUCCESS(tc, "get local address of client socket",
                       apr_socket_addr_get(&sa, APR_LOCAL, cd));
    APR_ASSERT_SUCCESS(tc, "get remote address of server socket",
                       apr_socket_addr_get(&ca, APR_REMOTE, sd));

    /* Check equivalence. */
    a = apr_psprintf(p, "%pI fam=%d", sa, sa->family);
    b = apr_psprintf(p, "%pI fam=%d", ca, ca->family);
    ABTS_STR_EQUAL(tc, a, b);

    ABTS_PTR_EQUAL(tc, subp, sa->pool);
    ABTS_PTR_EQUAL(tc, subp, ca->pool);

    apr_socket_close(cd);
    apr_socket_close(sd);
    apr_socket_close(ld);

    apr_pool_destroy(subp);
}

static void test_wait(abts_case *tc, void *data)
{
    apr_status_t rv;
    apr_socket_t *server;
    apr_socket_t *server_connection;
    apr_sockaddr_t *server_addr;
    apr_socket_t *client;
    apr_interval_time_t delay = 200000;
    apr_interval_time_t start_time;
    apr_interval_time_t end_time;
    apr_size_t nbytes;
    int connected = FALSE;

    server = setup_socket(tc);
    if (!server) return;

    rv = apr_sockaddr_info_get(&server_addr, socket_name, socket_type,
                               socket_port, 0, p);
    APR_ASSERT_SUCCESS(tc, "setting up sockaddr", rv);

    rv = apr_socket_create(&client, server_addr->family, SOCK_STREAM, 0, p);
    APR_ASSERT_SUCCESS(tc, "creating client socket", rv);

    rv = apr_socket_timeout_set(client, 0);
    APR_ASSERT_SUCCESS(tc, "setting client socket timeout", rv);

    rv = apr_socket_connect(client, server_addr);

    if (rv == APR_SUCCESS) {
        connected = TRUE;
    }
    else {
        ABTS_ASSERT(tc, "connecting client to server", APR_STATUS_IS_EINPROGRESS(rv));
    }

    rv = apr_socket_accept(&server_connection, server, p);
    APR_ASSERT_SUCCESS(tc, "accepting client connection", rv);

    if (!connected) {
        rv = apr_socket_connect(client, server_addr);
        APR_ASSERT_SUCCESS(tc, "connecting client to server", rv);
    }

    rv = apr_socket_timeout_set(client, delay);
    APR_ASSERT_SUCCESS(tc, "setting client socket timeout", rv);

    start_time = apr_time_monotonic();
    rv = apr_socket_wait(client, APR_WAIT_READ);
    ABTS_INT_EQUAL(tc, 1, APR_STATUS_IS_TIMEUP(rv));

    end_time = apr_time_monotonic();
    /* The wait is timed on another clock than apr_time_monotonic()'s on
     * some platforms (Windows: interrupt time against QPC), so it may end
     * a bit before delay by this clock.
     */
    ABTS_ASSERT(tc, "apr_socket_wait() waited for the time out",
                end_time - start_time >= delay - apr_time_from_msec(20));

    nbytes = 4;
    rv = apr_socket_send(server_connection, "data", &nbytes);
    APR_ASSERT_SUCCESS(tc, "Couldn't write to client", rv);

    rv = apr_socket_wait(client, APR_WAIT_READ);
    APR_ASSERT_SUCCESS(tc, "Wait for socket failed", rv);

    rv = apr_socket_close(server);
    APR_ASSERT_SUCCESS(tc, "couldn't close server socket", rv);
}

/* apr_socket_wait() for writing returns (ready) as soon as a non-blocking
 * connect() to a closed port is refused, as poll() reports it on Unix
 * (Windows' select() in the except set only).
 */
static void test_wait_connect_failed(abts_case *tc, void *data)
{
    apr_status_t rv;
    apr_socket_t *bound, *client;
    apr_sockaddr_t *sa, *to;
    apr_interval_time_t start_time, end_time;

    rv = apr_sockaddr_info_get(&sa, "127.0.0.1", APR_INET, 0, 0, p);
    APR_ASSERT_SUCCESS(tc, "getting the local address", rv);
    rv = apr_socket_create(&bound, APR_INET, SOCK_STREAM, APR_PROTO_TCP, p);
    APR_ASSERT_SUCCESS(tc, "creating a socket for a free port", rv);
    rv = apr_socket_bind(bound, sa);
    APR_ASSERT_SUCCESS(tc, "binding it", rv);
    rv = apr_socket_addr_get(&to, APR_LOCAL, bound);
    APR_ASSERT_SUCCESS(tc, "getting its address", rv);
    apr_socket_close(bound); /* a closed port, refused everywhere */

    rv = apr_socket_create(&client, APR_INET, SOCK_STREAM, APR_PROTO_TCP, p);
    APR_ASSERT_SUCCESS(tc, "creating the client socket", rv);
    rv = apr_socket_timeout_set(client, 0);
    APR_ASSERT_SUCCESS(tc, "setting the client socket non-blocking", rv);
    rv = apr_socket_connect(client, to);
    if (!APR_STATUS_IS_EINPROGRESS(rv)) {
        /* refused at once, nothing to wait for */
        apr_socket_close(client);
        return;
    }

    rv = apr_socket_timeout_set(client, apr_time_from_sec(10));
    APR_ASSERT_SUCCESS(tc, "setting the client socket timeout", rv);
    start_time = apr_time_monotonic();
    rv = apr_socket_wait(client, APR_WAIT_WRITE);
    end_time = apr_time_monotonic();
    APR_ASSERT_SUCCESS(tc, "apr_socket_wait() returns when the connect is refused", rv);
    ABTS_ASSERT(tc, "apr_socket_wait() returned before its time out",
                end_time - start_time < apr_time_from_sec(10));

    apr_socket_close(client);
}

#ifdef WIN32
/* apr_socket_wait() for writing doesn't return while the socket can't write,
 * even with out-of-band data waiting (TCP urgent data, not inline), which
 * Windows reports in select()'s except set.
 */
static void test_wait_urgent(abts_case *tc, void *data)
{
    apr_status_t rv;
    apr_socket_t *ls, *client, *server;
    apr_sockaddr_t *sa;
    apr_os_sock_t fd;
    apr_size_t len, total = 0;
    char buf[8192];

    rv = apr_sockaddr_info_get(&sa, "127.0.0.1", APR_INET, 0, 0, p);
    APR_ASSERT_SUCCESS(tc, "getting the local address", rv);
    rv = apr_socket_create(&ls, APR_INET, SOCK_STREAM, APR_PROTO_TCP, p);
    APR_ASSERT_SUCCESS(tc, "creating the listening socket", rv);
    rv = apr_socket_bind(ls, sa);
    APR_ASSERT_SUCCESS(tc, "binding it", rv);
    rv = apr_socket_listen(ls, 1);
    APR_ASSERT_SUCCESS(tc, "listening", rv);
    rv = apr_socket_addr_get(&sa, APR_LOCAL, ls);
    APR_ASSERT_SUCCESS(tc, "getting its address", rv);
    rv = apr_socket_create(&client, APR_INET, SOCK_STREAM, APR_PROTO_TCP, p);
    APR_ASSERT_SUCCESS(tc, "creating the client socket", rv);
    rv = apr_socket_connect(client, sa);
    APR_ASSERT_SUCCESS(tc, "connecting", rv);
    rv = apr_socket_accept(&server, ls, p);
    APR_ASSERT_SUCCESS(tc, "accepting", rv);
    apr_socket_close(ls);

    /* The client sends an urgent byte and never reads */
    apr_socket_opt_set(server, APR_SO_SNDBUF, 4096);
    apr_socket_opt_set(client, APR_SO_RCVBUF, 4096);
    rv = apr_os_sock_get(&fd, client);
    APR_ASSERT_SUCCESS(tc, "getting the client's socket", rv);
    ABTS_INT_EQUAL(tc, 1, (int)send(fd, "!", 1, MSG_OOB));
    apr_sleep(apr_time_from_msec(100));

    /* The server writes until it can't */
    memset(buf, 'x', sizeof(buf));
    apr_socket_timeout_set(server, 0);
    do {
        len = sizeof(buf);
        rv = apr_socket_send(server, buf, &len);
        total += len;
    } while (rv == APR_SUCCESS && total < 64 * 1024 * 1024);
    ABTS_ASSERT(tc, "filling the send buffer", APR_STATUS_IS_EAGAIN(rv));

    rv = apr_socket_timeout_set(server, apr_time_from_msec(200));
    APR_ASSERT_SUCCESS(tc, "setting the server socket timeout", rv);
    rv = apr_socket_wait(server, APR_WAIT_WRITE);
    ABTS_ASSERT(tc, apr_psprintf(p, "apr_socket_wait() for writing timed out (%d)", rv),
                APR_STATUS_IS_TIMEUP(rv));

    apr_socket_close(server);
    apr_socket_close(client);
}
#endif

/* Make sure that setting a connected socket non-blocking works
 * when the listening socket was non-blocking.
 * If APR thinks that non-blocking is inherited but it really
 * isn't, this testcase will fail.
 */
static void test_nonblock_inheritance(abts_case *tc, void *data)
{
    apr_status_t rv;
    apr_socket_t *sock;
    apr_socket_t *sock2;
    apr_proc_t proc;
    char buffer[10];
    apr_size_t length;
    int tries;

    sock = setup_socket(tc);
    if (!sock) return;

    rv = apr_socket_opt_set(sock, APR_SO_NONBLOCK, 1);
    APR_ASSERT_SUCCESS(tc, "Could not make listening socket nonblocking", rv);

    if (launch_child(tc, &proc, "write_after_delay", p) != APR_SUCCESS) {
        apr_socket_close(sock);
        return;
    }

    tries = 10;
    while (tries--) {
        rv = apr_socket_accept(&sock2, sock, p);
        if (!APR_STATUS_IS_EAGAIN(rv)) {
            break;
        }
        apr_sleep(apr_time_from_msec(50));
    }
    APR_ASSERT_SUCCESS(tc, "Problem with receiving connection", rv);

    rv = apr_socket_opt_set(sock2, APR_SO_NONBLOCK, 1);
    APR_ASSERT_SUCCESS(tc, "Could not make connected socket nonblocking", rv);

    length = sizeof buffer;
    rv = apr_socket_recv(sock2, buffer, &length);
    ABTS_ASSERT(tc, "should have gotten EAGAIN", APR_STATUS_IS_EAGAIN(rv));

    wait_child(tc, &proc);

    rv = apr_socket_close(sock2);
    APR_ASSERT_SUCCESS(tc, "Problem closing connected socket", rv);
    rv = apr_socket_close(sock);
    APR_ASSERT_SUCCESS(tc, "Problem closing socket", rv);
}

static void test_freebind(abts_case *tc, void *data)
{
#ifdef IP_FREEBIND
    apr_status_t rv;
    apr_socket_t *sock;
    apr_sockaddr_t *sa;
    apr_int32_t on;

    /* RFC 5737 address */
    rv = apr_sockaddr_info_get(&sa, "192.0.2.1", APR_INET, 8080, 0, p);
    APR_ASSERT_SUCCESS(tc, "Problem generating sockaddr", rv);

    rv = apr_socket_create(&sock, sa->family, SOCK_STREAM, APR_PROTO_TCP, p);
    APR_ASSERT_SUCCESS(tc, "Problem creating socket", rv);

    rv = apr_socket_opt_set(sock, APR_SO_REUSEADDR, 1);
    APR_ASSERT_SUCCESS(tc, "Could not set REUSEADDR on socket", rv);

    rv = apr_socket_opt_set(sock, APR_SO_FREEBIND, 1);
    APR_ASSERT_SUCCESS(tc, "Could not enable FREEBIND option", rv);

    rv = apr_socket_opt_get(sock, APR_SO_FREEBIND, &on);
    APR_ASSERT_SUCCESS(tc, "Could not retrieve FREEBIND option", rv);
    ABTS_INT_EQUAL(tc, 1, on);

    rv = apr_socket_bind(sock, sa);
    APR_ASSERT_SUCCESS(tc, "Problem binding to port with FREEBIND", rv);

    rv = apr_socket_close(sock);
    APR_ASSERT_SUCCESS(tc, "Problem closing socket", rv);
#endif
}

#define TEST_ZONE_ADDR "fe80::1"

#ifdef __linux__
/* Reasonable bet that "lo" will exist. */
#define TEST_ZONE_NAME "lo"
/* ... fill in other platforms here */
#endif

#ifdef TEST_ZONE_NAME
#define TEST_ZONE_FULLADDR TEST_ZONE_ADDR "%" TEST_ZONE_NAME
#endif

static void test_zone(abts_case *tc, void *data)
{
#if APR_HAVE_IPV6
    apr_sockaddr_t *sa;
    apr_status_t rv;
    const char *name = NULL;
    apr_uint32_t id = 0;

    rv = apr_sockaddr_info_get(&sa, "127.0.0.1", APR_INET, 8080, 0, p);
    APR_ASSERT_SUCCESS(tc, "Problem generating sockaddr", rv);

    /* Fail for an IPv4 address! */
    ABTS_INT_EQUAL(tc, APR_EBADIP,
                   apr_sockaddr_zone_set(sa, "1"));
    ABTS_INT_EQUAL(tc, APR_EBADIP,
                   apr_sockaddr_zone_get(sa, &name, &id, p));

    rv = apr_sockaddr_info_get(&sa, "::1", APR_INET6, 8080, 0, p);
    APR_ASSERT_SUCCESS(tc, "Problem generating sockaddr", rv);

    /* Fail for an address which isn't link-local */
    ABTS_INT_EQUAL(tc, APR_EBADIP, apr_sockaddr_zone_set(sa, "1"));

    rv = apr_sockaddr_info_get(&sa, TEST_ZONE_ADDR, APR_INET6, 8080, 0, p);
    APR_ASSERT_SUCCESS(tc, "Problem generating sockaddr", rv);

    ABTS_INT_EQUAL(tc, APR_EBADIP, apr_sockaddr_zone_get(sa, &name, &id, p));

#ifdef TEST_ZONE_NAME
    {
        apr_sockaddr_t *sa2;
        char buf[50];

        APR_ASSERT_SUCCESS(tc, "Set zone to " TEST_ZONE_NAME,
                           apr_sockaddr_zone_set(sa, TEST_ZONE_NAME));

        APR_ASSERT_SUCCESS(tc, "Get zone",
                           apr_sockaddr_zone_get(sa, NULL, NULL, p));

        APR_ASSERT_SUCCESS(tc, "Get zone",
                           apr_sockaddr_zone_get(sa, &name, &id, p));
        ABTS_STR_EQUAL(tc, TEST_ZONE_NAME, name);
        ABTS_INT_NEQUAL(tc, 0, id); /* Only guarantee is that it should be non-zero */

        {
            /* Neither the name of an interface nor a valid index */
            static const char *const bad[] = {
                "", "0", "01", "+1", "-1", " 1", "\t1", "1 ", "1x",
                "2147483648", "no-such-zone",
            };
            apr_uint32_t id2 = 0;
            int i;

            rv = apr_sockaddr_info_copy(&sa2, sa, p);
            APR_ASSERT_SUCCESS(tc, "Problem copying sockaddr", rv);

            for (i = 0; i < (int)(sizeof(bad) / sizeof(bad[0])); i++) {
                ABTS_INT_EQUAL(tc, APR_EGENERAL,
                               apr_sockaddr_zone_set(sa2, bad[i]));
            }
            /* ... which leave the zone as it was */
            APR_ASSERT_SUCCESS(tc, "Get zone",
                               apr_sockaddr_zone_get(sa2, NULL, &id2, p));
            ABTS_INT_EQUAL(tc, id, id2);

            APR_ASSERT_SUCCESS(tc, "Set numeric zone",
                               apr_sockaddr_zone_set(sa2, "2147483647"));
            APR_ASSERT_SUCCESS(tc, "Get zone",
                               apr_sockaddr_zone_get(sa2, NULL, &id2, p));
            ABTS_INT_EQUAL(tc, APR_INT32_MAX, id2);
        }

        /* Check string translation. */
        APR_ASSERT_SUCCESS(tc, "get IP address",
                           apr_sockaddr_ip_getbuf(buf, 50, sa));
        ABTS_STR_EQUAL(tc, TEST_ZONE_FULLADDR, buf);

        memset(buf, 'A', sizeof buf);
        ABTS_INT_EQUAL(tc, APR_ENOSPC, apr_sockaddr_ip_getbuf(buf, strlen(TEST_ZONE_ADDR), sa));
        ABTS_INT_EQUAL(tc, APR_ENOSPC, apr_sockaddr_ip_getbuf(buf, strlen(TEST_ZONE_FULLADDR), sa));

        APR_ASSERT_SUCCESS(tc, "get IP address",
                           apr_sockaddr_ip_getbuf(buf, strlen(TEST_ZONE_FULLADDR) + 1, sa));
        /* Check for overflow. */
        ABTS_INT_EQUAL(tc, 'A', buf[strlen(buf) + 1]);

        rv = apr_sockaddr_info_copy(&sa2, sa, p);
        APR_ASSERT_SUCCESS(tc, "Problem copying sockaddr", rv);

        /* Copy copied zone matches */
        APR_ASSERT_SUCCESS(tc, "Get zone",
                           apr_sockaddr_zone_get(sa2, &name, &id, p));
        ABTS_STR_EQUAL(tc, TEST_ZONE_NAME, name);
        ABTS_INT_NEQUAL(tc, 0, id); /* Only guarantee is that it should be non-zero */

        /* Should match self and copy */
        ABTS_INT_NEQUAL(tc, 0, apr_sockaddr_equal(sa, sa));
        ABTS_INT_NEQUAL(tc, 0, apr_sockaddr_equal(sa2, sa2));
        ABTS_INT_NEQUAL(tc, 0, apr_sockaddr_equal(sa2, sa));

        /* The same address and zone, parsed from a string */
        check_parse(tc, TEST_ZONE_FULLADDR, APR_UNSPEC, 8080,
                    APR_SOCKADDR_ZONE, APR_INET6, TEST_ZONE_FULLADDR);
        check_parse(tc, "[" TEST_ZONE_FULLADDR "]", APR_INET6, 8080,
                    APR_SOCKADDR_ZONE, APR_INET6, TEST_ZONE_FULLADDR);
        check_parse(tc, apr_psprintf(p, TEST_ZONE_ADDR "%%%u", id),
                    APR_UNSPEC, 8080, APR_SOCKADDR_ZONE, APR_INET6,
                    TEST_ZONE_FULLADDR);
        check_parse_fails(tc, TEST_ZONE_FULLADDR, APR_UNSPEC, 0, APR_EBADIP);
        check_parse_fails(tc, "::1%" TEST_ZONE_NAME, APR_UNSPEC,
                          APR_SOCKADDR_ZONE, APR_EBADIP);
        {
            static const char *const bad[] = {
                "%", "%0", "%01", "%+1", "%-1", "% 1", "%\t1", "%1 ",
                "%2147483648", "%no-such-zone", "%%" TEST_ZONE_NAME,
                "%" TEST_ZONE_NAME "%1",
                "%25" TEST_ZONE_NAME, /* not decoded as in a URI */
            };
            char longzone[400];
            int i;

            for (i = 0; i < (int)(sizeof(bad) / sizeof(bad[0])); i++) {
                check_parse_fails(tc, apr_pstrcat(p, TEST_ZONE_ADDR, bad[i],
                                                  NULL),
                                  APR_UNSPEC, APR_SOCKADDR_ZONE, APR_EBADIP);
            }

            /* Around the size of the buffer apr_sockaddr_parse() uses */
            for (i = 315; i < 325; i++) {
                memset(longzone, 'x', sizeof(longzone));
                memcpy(longzone, TEST_ZONE_ADDR "%",
                       strlen(TEST_ZONE_ADDR "%"));
                longzone[i] = '\0';
                check_parse_fails(tc, longzone, APR_UNSPEC,
                                  APR_SOCKADDR_ZONE, APR_EBADIP);
                check_parse_fails(tc, apr_pstrcat(p, "[", longzone, "]",
                                                  NULL),
                                  APR_UNSPEC, APR_SOCKADDR_ZONE, APR_EBADIP);
            }
        }

        /* Should not match against copy without zone set. */
        rv = apr_sockaddr_info_get(&sa2, TEST_ZONE_ADDR, APR_INET6, 8080, 0, p);
        APR_ASSERT_SUCCESS(tc, "Problem generating sockaddr", rv);

        ABTS_INT_EQUAL(tc, 0, apr_sockaddr_equal(sa2, sa));
    }
#endif /* TEST_ZONE_NAME */
#endif /* APR_HAVE_IPV6 */
}

/* A socket keeps its own copy of the address it's bound to, or connected
 * to for AF_UNIX: the caller's may come from a pool gone meanwhile
 */
static void test_addr_own_copy(abts_case *tc, void *data)
{
    const char *name = socket_name;
    apr_socket_t *sock;
    apr_sockaddr_t *sa, *own;
    apr_pool_t *sp;
    apr_status_t rv;

    if (socket_type == APR_UNIX) {
        name = apr_pstrcat(p, socket_name, "-own", NULL);
        apr_file_remove(name, p);
    }

    apr_pool_create(&sp, p);
    rv = apr_sockaddr_info_get(&sa, name, socket_type, 0, 0, sp);
    APR_ASSERT_SUCCESS(tc, "address to bind", rv);
    rv = apr_socket_create(&sock, sa->family, SOCK_STREAM, 0, p);
    APR_ASSERT_SUCCESS(tc, "socket to bind", rv);
    rv = apr_socket_bind(sock, sa);
    APR_ASSERT_SUCCESS(tc, "bind", rv);
    apr_pool_destroy(sp);
    rv = apr_socket_listen(sock, 1);
    APR_ASSERT_SUCCESS(tc, "listen", rv);
    rv = apr_socket_addr_get(&own, APR_LOCAL, sock);
    APR_ASSERT_SUCCESS(tc, "bound address", rv);
    ABTS_PTR_EQUAL(tc, p, own->pool);

#if APR_HAVE_SOCKADDR_UN
    if (socket_type == APR_UNIX) {
        apr_socket_t *client;
        const char *path;

        apr_pool_create(&sp, p);
        rv = apr_sockaddr_info_get(&sa, name, APR_UNIX, 0, 0, sp);
        APR_ASSERT_SUCCESS(tc, "address to connect", rv);
        rv = apr_socket_create(&client, APR_UNIX, SOCK_STREAM, 0, p);
        APR_ASSERT_SUCCESS(tc, "socket to connect", rv);
        rv = apr_socket_connect(client, sa);
        APR_ASSERT_SUCCESS(tc, "connect", rv);
        apr_pool_destroy(sp);
        rv = apr_socket_addr_get(&own, APR_LOCAL, client);
        APR_ASSERT_SUCCESS(tc, "connected address", rv);
        ABTS_STR_EQUAL(tc, name, own->hostname);
        path = own->hostname;
        rv = apr_socket_addr_get(&own, APR_REMOTE, client);
        APR_ASSERT_SUCCESS(tc, "remote address", rv);
        ABTS_STR_EQUAL(tc, name, own->hostname);

        /* Again (already connected) to the same path: the copy is reused */
        apr_pool_create(&sp, p);
        rv = apr_sockaddr_info_get(&sa, name, APR_UNIX, 0, 0, sp);
        APR_ASSERT_SUCCESS(tc, "address to connect again", rv);
        (void)apr_socket_connect(client, sa);
        apr_pool_destroy(sp);
        rv = apr_socket_addr_get(&own, APR_LOCAL, client);
        APR_ASSERT_SUCCESS(tc, "connected address again", rv);
        ABTS_PTR_EQUAL(tc, path, own->hostname);

        APR_ASSERT_SUCCESS(tc, "close the client", apr_socket_close(client));
    }
#endif

    /* For AF_UNIX, removes the file by the socket's own copy of the path */
    APR_ASSERT_SUCCESS(tc, "close the listener", apr_socket_close(sock));
}

/* Once connected to the unspecified address, a UDP socket has the remote
 * address that the system chose, not the one it was connected to before
 */
static void test_udp_connect_any(abts_case *tc, void *data)
{
    apr_socket_t *sock;
    apr_sockaddr_t *sa, *ra;
    apr_status_t rv;

    rv = apr_socket_create(&sock, APR_INET, SOCK_DGRAM, 0, p);
    APR_ASSERT_SUCCESS(tc, "UDP socket", rv);
    rv = apr_sockaddr_info_get(&sa, "localhost", APR_INET, 7771, 0, p);
    APR_ASSERT_SUCCESS(tc, "first address", rv);
    APR_ASSERT_SUCCESS(tc, "connect", apr_socket_connect(sock, sa));
    rv = apr_sockaddr_info_get(&sa, "0.0.0.0", APR_INET, 7772, 0, p);
    APR_ASSERT_SUCCESS(tc, "unspecified address", rv);
    rv = apr_socket_connect(sock, sa);
    if (rv != APR_SUCCESS) {
        apr_socket_close(sock);
        ABTS_NOT_IMPL(tc, "no connect to the unspecified address here");
        return;
    }
    rv = apr_socket_addr_get(&ra, APR_REMOTE, sock);
    APR_ASSERT_SUCCESS(tc, "remote address", rv);
    ABTS_INT_EQUAL(tc, 7772, ra->port);
    ABTS_PTR_EQUAL(tc, NULL, ra->hostname);
    apr_socket_close(sock);
}

#if APR_HAS_SENDFILE
/* apr_socket_sendfile() leaves the socket as it was, not corked, whether
 * there are headers, trailers or both, and when it times out
 */
static void test_sendfile_uncorked(abts_case *tc, void *data)
{
    static const char fname[] = "data/sendfile_uncorked.dat";
    struct iovec hdr, trl;
    apr_hdtr_t hdtr;
    apr_socket_t *s1, *s2;
    apr_file_t *f;
    apr_off_t off;
    apr_size_t len;
    apr_int32_t on;
    apr_status_t rv;
    int i;

    hdr.iov_base = "header";
    hdr.iov_len = 6;
    trl.iov_base = "trailer";
    trl.iov_len = 7;
    rv = apr_file_open(&f, fname, APR_FOPEN_READ | APR_FOPEN_WRITE | APR_FOPEN_CREATE
                                  | APR_FOPEN_TRUNCATE | APR_FOPEN_BINARY
                                  | APR_FOPEN_SENDFILE_ENABLED,
                       APR_FPROT_OS_DEFAULT, p);
    APR_ASSERT_SUCCESS(tc, "create the file", rv);
    APR_ASSERT_SUCCESS(tc, "extend the file", apr_file_trunc(f, 16 * 1024 * 1024));

    for (i = 1; i <= 4; i++) {
        memset(&hdtr, 0, sizeof(hdtr));
        if (i & 1) {
            hdtr.headers = &hdr;
            hdtr.numheaders = 1;
        }
        if (i & 2 || i == 4) {
            hdtr.trailers = &trl;
            hdtr.numtrailers = 1;
        }
        rv = apr_socket_pair_create(&s1, &s2, APR_INET, SOCK_STREAM, p);
        APR_ASSERT_SUCCESS(tc, "socket pair", rv);
        if (rv != APR_SUCCESS) {
            break;
        }
        off = 0;
        if (i < 4) {
            len = 100;
            rv = apr_socket_sendfile(s1, f, &hdtr, &off, &len, 0);
            APR_ASSERT_SUCCESS(tc, "sendfile", rv);
        }
        else {
            /* The peer doesn't read */
            apr_socket_timeout_set(s1, apr_time_from_msec(50));
            do {
                len = 1024 * 1024;
                rv = apr_socket_sendfile(s1, f, &hdtr, &off, &len, 0);
            } while (rv == APR_SUCCESS);
            ABTS_ASSERT(tc, "sendfile times out", APR_STATUS_IS_TIMEUP(rv));
        }
        rv = apr_socket_opt_get(s1, APR_TCP_NOPUSH, &on);
        APR_ASSERT_SUCCESS(tc, "get APR_TCP_NOPUSH", rv);
        ABTS_ASSERT(tc, apr_psprintf(p, "not corked after sendfile %d", i), !on);
        apr_socket_close(s1);
        apr_socket_close(s2);
    }
    apr_file_close(f);
    apr_file_remove(fname, p);
}
#endif

/* An IP address is read with its family's size, not the caller's salen */
static void test_addr_wrong_salen(abts_case *tc, void *data)
{
    apr_sockaddr_t *sa, *cp;
    char *ip;
    apr_status_t rv;

    rv = apr_sockaddr_info_get(&sa, "10.1.2.3", APR_INET, 8080, 0, p);
    APR_ASSERT_SUCCESS(tc, "IPv4 address", rv);
    sa->salen = 0;
    APR_ASSERT_SUCCESS(tc, "copy", apr_sockaddr_info_copy(&cp, sa, p));
    ABTS_ASSERT(tc, "the copy equals the source", apr_sockaddr_equal(cp, sa));
    APR_ASSERT_SUCCESS(tc, "ip_get", apr_sockaddr_ip_get(&ip, cp));
    ABTS_STR_EQUAL(tc, "10.1.2.3", ip);
    ABTS_ASSERT(tc, "the copy's salen is its family's",
                cp->salen == sizeof(struct sockaddr_in));

    /* A numeric name, the address needing no resolver */
    rv = apr_sockaddr_info_get(&sa, "127.0.0.1", APR_INET, 80, 0, p);
    APR_ASSERT_SUCCESS(tc, "loopback address", rv);
    sa->salen = 0;
    APR_ASSERT_SUCCESS(tc, "getnameinfo", apr_getnameinfo(&ip, sa, NI_NUMERICHOST));
    ABTS_STR_EQUAL(tc, "127.0.0.1", ip);
}

/* Connecting with a copy of the listener's address whose salen is wrong (more
 * than the union) works, APR giving the system the family's size
 */
static void check_connect_wrong_salen(abts_case *tc, int family,
                                      const char *name)
{
    apr_sockaddr_t *sa, *ls_addr, *cp, *remote;
    apr_socket_t *ls, *cs;
    apr_status_t rv;

    rv = apr_sockaddr_info_get(&sa, name, family, 0, 0, p);
    APR_ASSERT_SUCCESS(tc, "listener's address", rv);
    rv = apr_socket_create(&ls, family, SOCK_STREAM, APR_PROTO_TCP, p);
    if (APR_STATUS_IS_EAFNOSUPPORT(rv)) {
        ABTS_NOT_IMPL(tc, "family not enabled");
        return;
    }
    APR_ASSERT_SUCCESS(tc, "listener", rv);
    if (apr_socket_bind(ls, sa) != APR_SUCCESS) {
        apr_socket_close(ls);
        ABTS_NOT_IMPL(tc, "no such address here");
        return;
    }
    APR_ASSERT_SUCCESS(tc, "listen", apr_socket_listen(ls, 1));
    rv = apr_socket_addr_get(&ls_addr, APR_LOCAL, ls);
    APR_ASSERT_SUCCESS(tc, "listener's own address", rv);
    APR_ASSERT_SUCCESS(tc, "copy", apr_sockaddr_info_copy(&cp, ls_addr, p));
    cp->salen = 4096;
    rv = apr_socket_create(&cs, family, SOCK_STREAM, APR_PROTO_TCP, p);
    APR_ASSERT_SUCCESS(tc, "client", rv);
    APR_ASSERT_SUCCESS(tc, "connect", apr_socket_connect(cs, cp));
    rv = apr_socket_addr_get(&remote, APR_REMOTE, cs);
    APR_ASSERT_SUCCESS(tc, "remote address", rv);
    ABTS_ASSERT(tc, "the remote address is the listener's",
                apr_sockaddr_equal(remote, ls_addr) && remote->port == ls_addr->port);
    APR_ASSERT_SUCCESS(tc, "client close", apr_socket_close(cs));
    APR_ASSERT_SUCCESS(tc, "listener close", apr_socket_close(ls));
}

static void test_connect_wrong_salen(abts_case *tc, void *data)
{
    check_connect_wrong_salen(tc, APR_INET, "127.0.0.1");
}

static void test_connect_wrong_salen6(abts_case *tc, void *data)
{
#if APR_HAVE_IPV6
    check_connect_wrong_salen(tc, APR_INET6, "::1");
#else
    ABTS_NOT_IMPL(tc, "IPv6");
#endif
}

/* An apr_sockaddr_t cut to the size of APR 1.7's on Windows (its fields
 * before the union, and an IPv6 address's room in it) is no more than what
 * APR may read or write of an IP address.  It sits before guard bytes, which
 * must remain unchanged; reads past it can't be detected portably, the code's
 * rule of reading an address within its family's size covering them.
 */
#if APR_HAVE_IPV6
#define SMALL_SOCKADDR_LEN (APR_OFFSETOF(apr_sockaddr_t, sa) \
                            + sizeof(struct sockaddr_in6))
#else
#define SMALL_SOCKADDR_LEN (APR_OFFSETOF(apr_sockaddr_t, sa) \
                            + sizeof(struct sockaddr_in))
#endif
#define SMALL_GUARD_LEN 64
#define SMALL_GUARD_BYTE 0xA5

static apr_sockaddr_t *small_sockaddr_make(abts_case *tc, apr_port_t port)
{
    apr_sockaddr_t *full, *small;
    char *buf;

    buf = apr_palloc(p, SMALL_SOCKADDR_LEN + SMALL_GUARD_LEN);
    memset(buf, 0, SMALL_SOCKADDR_LEN);
    memset(buf + SMALL_SOCKADDR_LEN, SMALL_GUARD_BYTE, SMALL_GUARD_LEN);
    small = (apr_sockaddr_t *)buf;

    APR_ASSERT_SUCCESS(tc, "127.0.0.1",
                       apr_sockaddr_info_get(&full, "127.0.0.1", APR_INET,
                                             port, 0, p));
    /* The header's pointers set before copying it, so that the compiler
     * doesn't see them stored in a too small object
     */
    full->ipaddr_ptr = buf + APR_OFFSETOF(apr_sockaddr_t, sa.sin.sin_addr);
    full->next = NULL;
    memcpy(small, full, APR_OFFSETOF(apr_sockaddr_t, sa));
    memcpy(buf + APR_OFFSETOF(apr_sockaddr_t, sa), &full->sa.sin,
           sizeof(struct sockaddr_in));
    return small;
}

static int small_sockaddr_guard_ok(const apr_sockaddr_t *small)
{
    const unsigned char *guard = (const unsigned char *)small
                                 + SMALL_SOCKADDR_LEN;
    int i;

    for (i = 0; i < SMALL_GUARD_LEN; i++) {
        if (guard[i] != SMALL_GUARD_BYTE) {
            return 0;
        }
    }
    return 1;
}

static void test_small_sockaddr(abts_case *tc, void *data)
{
    apr_sockaddr_t *small, *to, *from, *full, *l1, *l2, *remote;
    apr_socket_t *s1, *s2, *ls, *cs, *as;
    char buf[16], *ip;
    apr_size_t len;
    apr_status_t rv;

    /* UDP: bind, sendto and recvfrom */
    small = small_sockaddr_make(tc, 0);
    rv = apr_socket_create(&s1, APR_INET, SOCK_DGRAM, APR_PROTO_UDP, p);
    APR_ASSERT_SUCCESS(tc, "first UDP socket", rv);
    APR_ASSERT_SUCCESS(tc, "bind", apr_socket_bind(s1, small));
    ABTS_ASSERT(tc, "bind leaves the guard", small_sockaddr_guard_ok(small));
    APR_ASSERT_SUCCESS(tc, "local address", apr_socket_addr_get(&l1, APR_LOCAL, s1));

    APR_ASSERT_SUCCESS(tc, "127.0.0.1",
                       apr_sockaddr_info_get(&full, "127.0.0.1", APR_INET, 0, 0, p));
    rv = apr_socket_create(&s2, APR_INET, SOCK_DGRAM, APR_PROTO_UDP, p);
    APR_ASSERT_SUCCESS(tc, "second UDP socket", rv);
    APR_ASSERT_SUCCESS(tc, "second bind", apr_socket_bind(s2, full));
    APR_ASSERT_SUCCESS(tc, "second local address",
                       apr_socket_addr_get(&l2, APR_LOCAL, s2));
    APR_ASSERT_SUCCESS(tc, "timeout", apr_socket_timeout_set(s2, apr_time_from_sec(10)));

    to = small_sockaddr_make(tc, l2->port);
    len = 4;
    APR_ASSERT_SUCCESS(tc, "sendto", apr_socket_sendto(s1, to, 0, "ping", &len));
    ABTS_SIZE_EQUAL(tc, 4, len);
    ABTS_ASSERT(tc, "sendto leaves the guard", small_sockaddr_guard_ok(to));

    from = small_sockaddr_make(tc, 0);
    len = sizeof(buf);
    APR_ASSERT_SUCCESS(tc, "recvfrom", apr_socket_recvfrom(from, s2, 0, buf, &len));
    ABTS_SIZE_EQUAL(tc, 4, len);
    ABTS_ASSERT(tc, "recvfrom leaves the guard", small_sockaddr_guard_ok(from));
    ABTS_ASSERT(tc, "the sender is the first socket",
                from->port == l1->port && apr_sockaddr_equal(from, l1));
    APR_ASSERT_SUCCESS(tc, "ip_get", apr_sockaddr_ip_get(&ip, from));
    ABTS_STR_EQUAL(tc, "127.0.0.1", ip);
    ABTS_ASSERT(tc, "equal to the full address",
                apr_sockaddr_equal(small, small) && apr_sockaddr_equal(to, l2));
    ABTS_ASSERT(tc, "equal reads leave the guard",
                small_sockaddr_guard_ok(small) && small_sockaddr_guard_ok(to)
                && small_sockaddr_guard_ok(from));
    apr_socket_close(s1);
    apr_socket_close(s2);

    /* TCP: connect */
    rv = apr_socket_create(&ls, APR_INET, SOCK_STREAM, APR_PROTO_TCP, p);
    APR_ASSERT_SUCCESS(tc, "listener", rv);
    APR_ASSERT_SUCCESS(tc, "listener's bind", apr_socket_bind(ls, full));
    APR_ASSERT_SUCCESS(tc, "listen", apr_socket_listen(ls, 1));
    APR_ASSERT_SUCCESS(tc, "listener's address", apr_socket_addr_get(&l1, APR_LOCAL, ls));
    APR_ASSERT_SUCCESS(tc, "timeout", apr_socket_timeout_set(ls, apr_time_from_sec(10)));

    small = small_sockaddr_make(tc, l1->port);
    rv = apr_socket_create(&cs, APR_INET, SOCK_STREAM, APR_PROTO_TCP, p);
    APR_ASSERT_SUCCESS(tc, "client", rv);
    APR_ASSERT_SUCCESS(tc, "connect", apr_socket_connect(cs, small));
    ABTS_ASSERT(tc, "connect leaves the guard", small_sockaddr_guard_ok(small));
    APR_ASSERT_SUCCESS(tc, "accept", apr_socket_accept(&as, ls, p));
    APR_ASSERT_SUCCESS(tc, "remote address", apr_socket_addr_get(&remote, APR_REMOTE, cs));
    ABTS_ASSERT(tc, "the remote address is the listener's",
                remote->port == l1->port && apr_sockaddr_equal(remote, small));
    ABTS_ASSERT(tc, "equal leaves the guard", small_sockaddr_guard_ok(small));
    apr_socket_close(as);
    apr_socket_close(cs);
    apr_socket_close(ls);
}

#if APR_HAVE_SOCKADDR_UN
/* Windows has AF_UNIX sockets from Windows 10 1803 */
static int unix_sockets_supported(void)
{
    apr_socket_t *sock;

    if (apr_socket_create(&sock, APR_UNIX, SOCK_STREAM, 0, p) != APR_SUCCESS) {
        return 0;
    }
    apr_socket_close(sock);
    return 1;
}

static void unix_sockets_not_impl(abts_case *tc, void *data)
{
    ABTS_NOT_IMPL(tc, "AF_UNIX sockets");
}

/* An absolute path, in the temporary directory on Windows */
static char *unix_socket_name(void)
{
#ifdef WIN32
    const char *dir;
    char *name;

    if (apr_temp_dir_get(&dir, p) == APR_SUCCESS
        && apr_filepath_merge(&name, dir, "apr-socket", APR_FILEPATH_NATIVE,
                              p) == APR_SUCCESS) {
        return name;
    }
#endif
    return UNIX_SOCKET_NAME;
}
#endif

/* Send msg on from, receive it on to (polled first) */
static void pair_send_recv(abts_case *tc, apr_socket_t *from,
                           apr_socket_t *to, const char *msg)
{
    apr_pollfd_t pfd;
    apr_int32_t nsds;
    apr_size_t len = strlen(msg);
    char buf[32];
    apr_status_t rv;

    rv = apr_socket_send(from, msg, &len);
    APR_ASSERT_SUCCESS(tc, "send on the pair", rv);
    ABTS_SIZE_EQUAL(tc, strlen(msg), len);

    memset(&pfd, 0, sizeof(pfd));
    pfd.desc_type = APR_POLL_SOCKET;
    pfd.desc.s = to;
    pfd.reqevents = APR_POLLIN;
    rv = apr_poll(&pfd, 1, &nsds, apr_time_from_sec(5));
    APR_ASSERT_SUCCESS(tc, "poll the pair", rv);
    ABTS_INT_EQUAL(tc, 1, nsds);
    ABTS_ASSERT(tc, "pair readable", (pfd.rtnevents & APR_POLLIN) != 0);

    len = sizeof(buf);
    rv = apr_socket_recv(to, buf, &len);
    APR_ASSERT_SUCCESS(tc, "recv on the pair", rv);
    ABTS_SIZE_EQUAL(tc, strlen(msg), len);
    ABTS_ASSERT(tc, "same bytes", len == strlen(msg)
                                  && memcmp(buf, msg, len) == 0);
}

static void test_socket_pair(abts_case *tc, void *data)
{
    static const struct {
        int family;
        const char *name;
    } families[] = {
        { APR_UNIX, "APR_UNIX" },
        { APR_INET, "APR_INET" },
#if APR_HAVE_IPV6
        { APR_INET6, "APR_INET6" },
#endif
    };
    static const int types[] = { SOCK_STREAM, SOCK_DGRAM };
    apr_socket_t *s1, *s2;
    apr_interval_time_t t;
    apr_status_t rv;
    int f, i, j;

    for (f = 0; f < (int)(sizeof(families) / sizeof(families[0])); f++) {
        for (i = 0; i < 2; i++) {
            const char *what = apr_psprintf(p, "apr_socket_pair_create(%s, %s)",
                                            families[f].name,
                                            types[i] == SOCK_STREAM
                                            ? "SOCK_STREAM" : "SOCK_DGRAM");

            rv = apr_socket_pair_create(&s1, &s2, families[f].family,
                                        types[i], p);
            if (rv == APR_ENOTIMPL) {
                ABTS_NOT_IMPL(tc, what);
                continue;
            }
            APR_ASSERT_SUCCESS(tc, what, rv);
            if (rv != APR_SUCCESS) {
                continue;
            }

            /* Addresses of the family, local and remote, for both ends */
            for (j = 0; j < 2; j++) {
                apr_socket_t *s = j ? s2 : s1;
                apr_sockaddr_t *sa;

                APR_ASSERT_SUCCESS(tc, "local address of the pair",
                                   apr_socket_addr_get(&sa, APR_LOCAL, s));
                ABTS_INT_EQUAL(tc, families[f].family, sa->family);
                APR_ASSERT_SUCCESS(tc, "remote address of the pair",
                                   apr_socket_addr_get(&sa, APR_REMOTE, s));
                ABTS_INT_EQUAL(tc, families[f].family, sa->family);
            }

            /* Blocking, with no timeout */
            APR_ASSERT_SUCCESS(tc, "timeout of s1",
                               apr_socket_timeout_get(s1, &t));
            ABTS_INT_EQUAL(tc, -1, (int)t);
            APR_ASSERT_SUCCESS(tc, "timeout of s2",
                               apr_socket_timeout_get(s2, &t));
            ABTS_INT_EQUAL(tc, -1, (int)t);

            pair_send_recv(tc, s1, s2, "from s1");
            pair_send_recv(tc, s2, s1, "from s2");

            APR_ASSERT_SUCCESS(tc, "close s1", apr_socket_close(s1));
            APR_ASSERT_SUCCESS(tc, "close s2", apr_socket_close(s2));
        }
    }
}

#if APR_HAVE_SOCKADDR_UN
/* A bound AF_UNIX socket's file is removed on close, unless
 * APR_SO_UNIX_KEEP_FILE is set
 */
static void test_unix_keep_file(abts_case *tc, void *data)
{
    const char *name = apr_pstrcat(p, socket_name, "-keep", NULL);
    apr_finfo_t finfo;
    apr_status_t rv;
    int keep, exists;

    for (keep = 0; keep < 2; keep++) {
        apr_sockaddr_t *sa;
        apr_socket_t *sock;

        apr_file_remove(name, p);
        rv = apr_sockaddr_info_get(&sa, name, APR_UNIX, 0, 0, p);
        APR_ASSERT_SUCCESS(tc, "AF_UNIX address", rv);
        rv = apr_socket_create(&sock, APR_UNIX, SOCK_STREAM, 0, p);
        APR_ASSERT_SUCCESS(tc, "AF_UNIX socket", rv);
        if (keep) {
            rv = apr_socket_opt_set(sock, APR_SO_UNIX_KEEP_FILE, 1);
            APR_ASSERT_SUCCESS(tc, "set APR_SO_UNIX_KEEP_FILE", rv);
        }
        rv = apr_socket_bind(sock, sa);
        APR_ASSERT_SUCCESS(tc, "bind the AF_UNIX socket", rv);
        rv = apr_stat(&finfo, name, APR_FINFO_TYPE, p);
        exists = rv == APR_SUCCESS || APR_STATUS_IS_INCOMPLETE(rv);
        ABTS_ASSERT(tc, "the file exists once bound", exists);

        APR_ASSERT_SUCCESS(tc, "close the AF_UNIX socket",
                           apr_socket_close(sock));
        rv = apr_stat(&finfo, name, APR_FINFO_TYPE, p);
        exists = rv == APR_SUCCESS || APR_STATUS_IS_INCOMPLETE(rv);
        if (keep) {
            ABTS_ASSERT(tc, "the file is kept", exists);
        }
        else {
            ABTS_ASSERT(tc, "the file is removed", APR_STATUS_IS_ENOENT(rv));
        }
    }
    apr_file_remove(name, p);
}
#endif

#if APR_HAVE_SOCKADDR_UN
/* A path too long for sun_path is refused, not truncated into another */
static void test_unix_path_too_long(abts_case *tc, void *data)
{
    apr_sockaddr_t *sa;
    char *name = apr_palloc(p, sizeof(sa->sa.unx.sun_path) + 1);
    apr_status_t rv;

    memset(name, 'x', sizeof(sa->sa.unx.sun_path));
    name[0] = '/';
    name[sizeof(sa->sa.unx.sun_path)] = '\0';
    rv = apr_sockaddr_info_get(&sa, name, APR_UNIX, 0, 0, p);
    ABTS_ASSERT(tc, "a too long path is refused",
                APR_STATUS_IS_ENAMETOOLONG(rv));

    name[sizeof(sa->sa.unx.sun_path) - 1] = '\0';
    rv = apr_sockaddr_info_get(&sa, name, APR_UNIX, 0, 0, p);
    APR_ASSERT_SUCCESS(tc, "the longest path is taken", rv);
}

/* A bound socket's file is removed on close even when its address has no
 * hostname (one not made by apr_sockaddr_info_get())
 */
static void test_unix_unnamed_bound(abts_case *tc, void *data)
{
    const char *name = apr_pstrcat(p, socket_name, "-unnamed", NULL);
    apr_socket_t *sock;
    apr_sockaddr_t *sa;
    apr_finfo_t finfo;
    apr_status_t rv;

    apr_file_remove(name, p);
    rv = apr_sockaddr_info_get(&sa, name, APR_UNIX, 0, 0, p);
    APR_ASSERT_SUCCESS(tc, "AF_UNIX address", rv);
    sa->hostname = NULL;
    rv = apr_socket_create(&sock, APR_UNIX, SOCK_STREAM, 0, p);
    APR_ASSERT_SUCCESS(tc, "AF_UNIX socket", rv);
    APR_ASSERT_SUCCESS(tc, "bind", apr_socket_bind(sock, sa));
    APR_ASSERT_SUCCESS(tc, "close", apr_socket_close(sock));
    rv = apr_stat(&finfo, name, APR_FINFO_TYPE, p);
    ABTS_ASSERT(tc, "the file is removed", APR_STATUS_IS_ENOENT(rv));
    apr_file_remove(name, p);
}

/* A client bound to its own path keeps it as its local address once
 * connected: closing it removes its file, not the server's
 */
static void test_unix_bound_client(abts_case *tc, void *data)
{
    const char *srv = apr_pstrcat(p, socket_name, "-srv", NULL);
    const char *cli = apr_pstrcat(p, socket_name, "-cli", NULL);
    apr_socket_t *ls, *cs;
    apr_sockaddr_t *sa, *ca;
    apr_finfo_t finfo;
    apr_status_t rv;

    apr_file_remove(srv, p);
    apr_file_remove(cli, p);
    rv = apr_sockaddr_info_get(&sa, srv, APR_UNIX, 0, 0, p);
    APR_ASSERT_SUCCESS(tc, "server address", rv);
    rv = apr_sockaddr_info_get(&ca, cli, APR_UNIX, 0, 0, p);
    APR_ASSERT_SUCCESS(tc, "client address", rv);

    rv = apr_socket_create(&ls, APR_UNIX, SOCK_STREAM, 0, p);
    APR_ASSERT_SUCCESS(tc, "server socket", rv);
    APR_ASSERT_SUCCESS(tc, "server bind", apr_socket_bind(ls, sa));
    APR_ASSERT_SUCCESS(tc, "server listen", apr_socket_listen(ls, 1));

    rv = apr_socket_create(&cs, APR_UNIX, SOCK_STREAM, 0, p);
    APR_ASSERT_SUCCESS(tc, "client socket", rv);
    APR_ASSERT_SUCCESS(tc, "client bind", apr_socket_bind(cs, ca));
    APR_ASSERT_SUCCESS(tc, "client connect", apr_socket_connect(cs, sa));
    APR_ASSERT_SUCCESS(tc, "client close", apr_socket_close(cs));

    rv = apr_stat(&finfo, srv, APR_FINFO_TYPE, p);
    ABTS_ASSERT(tc, "the server's file stays",
                rv == APR_SUCCESS || APR_STATUS_IS_INCOMPLETE(rv));
    rv = apr_stat(&finfo, cli, APR_FINFO_TYPE, p);
    ABTS_ASSERT(tc, "the client's file is removed", APR_STATUS_IS_ENOENT(rv));

    APR_ASSERT_SUCCESS(tc, "server close", apr_socket_close(ls));
    apr_file_remove(cli, p);
}
#endif

#if APR_HAVE_SOCKADDR_UN
/* A datagram from a peer bound to a path filling sun_path without a NUL
 * (where the system allows it) gives that path NUL-terminated, even into
 * an address whose byte past sun_path is not
 */
static void test_unix_full_path_peer(abts_case *tc, void *data)
{
    const char *srv = apr_pstrcat(p, socket_name, "-full", NULL);
    apr_sockaddr_t *sa, *ca, from;
    apr_socket_t *rs, *ss;
    apr_size_t len, size;
    apr_finfo_t finfo;
    const char *dir;
    char buf[8], *full, *ip;
    apr_status_t rv;

    rv = apr_temp_dir_get(&dir, p);
    APR_ASSERT_SUCCESS(tc, "temp dir", rv);
    rv = apr_sockaddr_info_get(&ca, "/x", APR_UNIX, 0, 0, p);
    APR_ASSERT_SUCCESS(tc, "sender's address", rv);
    size = sizeof(ca->sa.unx.sun_path);
    len = strlen(dir);
    if (len + 2 > size) {
        ABTS_NOT_IMPL(tc, "temp dir too long for a full sun_path");
        return;
    }
    full = apr_palloc(p, size + 1);
    memcpy(full, dir, len);
    full[len] = '/';
    memset(full + len + 1, 'x', size - len - 1);
    full[size] = '\0';
    /* The sender's address: sun_path filled up with the path, no NUL */
    memcpy(ca->sa.unx.sun_path, full, size);
    ca->hostname = full;
    apr_file_remove(full, p);
    apr_file_remove(srv, p);

    rv = apr_socket_create(&rs, APR_UNIX, SOCK_DGRAM, 0, p);
    if (rv != APR_SUCCESS) {
        ABTS_NOT_IMPL(tc, "no AF_UNIX datagrams here");
        return;
    }
    rv = apr_sockaddr_info_get(&sa, srv, APR_UNIX, 0, 0, p);
    APR_ASSERT_SUCCESS(tc, "receiver's address", rv);
    APR_ASSERT_SUCCESS(tc, "receiver's bind", apr_socket_bind(rs, sa));
    rv = apr_socket_create(&ss, APR_UNIX, SOCK_DGRAM, 0, p);
    APR_ASSERT_SUCCESS(tc, "sender's socket", rv);
    rv = apr_socket_bind(ss, ca);
    if (rv != APR_SUCCESS) {
        apr_socket_close(ss);
        apr_socket_close(rs);
        ABTS_NOT_IMPL(tc, "no AF_UNIX path filling sun_path here");
        return;
    }
    len = 1;
    APR_ASSERT_SUCCESS(tc, "send", apr_socket_sendto(ss, sa, 0, "x", &len));

    /* No NUL past sun_path, as in an address on the stack */
    memset(&from, 'X', sizeof(from));
    from.pool = p;
    len = sizeof(buf);
    rv = apr_socket_recvfrom(&from, rs, 0, buf, &len);
    APR_ASSERT_SUCCESS(tc, "receive", rv);
    ABTS_STR_EQUAL(tc, full, from.sa.unx.sun_path);
    rv = apr_sockaddr_ip_get(&ip, &from);
    APR_ASSERT_SUCCESS(tc, "the full path as a string", rv);
    ABTS_STR_EQUAL(tc, full, ip);

    APR_ASSERT_SUCCESS(tc, "sender's close", apr_socket_close(ss));
    rv = apr_stat(&finfo, full, APR_FINFO_TYPE, p);
    ABTS_ASSERT(tc, "the sender's file is removed", APR_STATUS_IS_ENOENT(rv));
    APR_ASSERT_SUCCESS(tc, "receiver's close", apr_socket_close(rs));
}

/* An address that receives a longer path then a shorter one has the latter
 * only, though the system may return it with no NUL (BSDs, when the peer
 * was bound without one)
 */
static void test_unix_shorter_path_peer(abts_case *tc, void *data)
{
    const char *srv = apr_pstrcat(p, socket_name, "-peer", NULL);
    const char *names[2];
    apr_sockaddr_t *sa, *ca, from;
    apr_socket_t *rs, *ss;
    apr_size_t len;
    char buf[8];
    apr_status_t rv;
    int i;

    names[0] = apr_pstrcat(p, socket_name, "-longer", NULL);
    names[1] = apr_pstrcat(p, socket_name, "-l", NULL);
    rv = apr_socket_create(&rs, APR_UNIX, SOCK_DGRAM, 0, p);
    if (rv != APR_SUCCESS) {
        ABTS_NOT_IMPL(tc, "no AF_UNIX datagrams here");
        return;
    }
    apr_file_remove(srv, p);
    rv = apr_sockaddr_info_get(&sa, srv, APR_UNIX, 0, 0, p);
    APR_ASSERT_SUCCESS(tc, "receiver's address", rv);
    APR_ASSERT_SUCCESS(tc, "receiver's bind", apr_socket_bind(rs, sa));
    memset(&from, 0, sizeof(from));
    from.pool = p;
    for (i = 0; i < 2; i++) {
        apr_file_remove(names[i], p);
        rv = apr_sockaddr_info_get(&ca, names[i], APR_UNIX, 0, 0, p);
        APR_ASSERT_SUCCESS(tc, "sender's address", rv);
        rv = apr_socket_create(&ss, APR_UNIX, SOCK_DGRAM, 0, p);
        APR_ASSERT_SUCCESS(tc, "sender's socket", rv);
        APR_ASSERT_SUCCESS(tc, "sender's bind", apr_socket_bind(ss, ca));
        len = 1;
        APR_ASSERT_SUCCESS(tc, "send", apr_socket_sendto(ss, sa, 0, "x", &len));
        len = sizeof(buf);
        rv = apr_socket_recvfrom(&from, rs, 0, buf, &len);
        APR_ASSERT_SUCCESS(tc, "receive", rv);
        ABTS_STR_EQUAL(tc, names[i], from.sa.unx.sun_path);
        APR_ASSERT_SUCCESS(tc, "sender's close", apr_socket_close(ss));
    }
    APR_ASSERT_SUCCESS(tc, "receiver's close", apr_socket_close(rs));
}

/* A listener adopted by its descriptor, whose family APR doesn't know until
 * it asks the system, gives its accepted sockets AF_UNIX addresses
 */
static void test_unix_os_sock_put(abts_case *tc, void *data)
{
    const char *name = apr_pstrcat(p, socket_name, "-put", NULL);
    apr_socket_t *ls, *put = NULL, *cs, *as;
    apr_sockaddr_t *sa, *la;
    apr_os_sock_t fd;
    apr_status_t rv;

    apr_file_remove(name, p);
    rv = apr_sockaddr_info_get(&sa, name, APR_UNIX, 0, 0, p);
    APR_ASSERT_SUCCESS(tc, "AF_UNIX address", rv);
    rv = apr_socket_create(&ls, APR_UNIX, SOCK_STREAM, 0, p);
    APR_ASSERT_SUCCESS(tc, "listener", rv);
    APR_ASSERT_SUCCESS(tc, "bind", apr_socket_bind(ls, sa));
    APR_ASSERT_SUCCESS(tc, "listen", apr_socket_listen(ls, 1));
    apr_os_sock_get(&fd, ls);
    APR_ASSERT_SUCCESS(tc, "adopt", apr_os_sock_put(&put, &fd, p));
    rv = apr_socket_addr_get(&la, APR_LOCAL, put);
    APR_ASSERT_SUCCESS(tc, "adopted listener's address", rv);
    ABTS_INT_EQUAL(tc, APR_UNIX, la->family);

    rv = apr_socket_create(&cs, APR_UNIX, SOCK_STREAM, 0, p);
    APR_ASSERT_SUCCESS(tc, "client", rv);
    APR_ASSERT_SUCCESS(tc, "connect", apr_socket_connect(cs, sa));
    APR_ASSERT_SUCCESS(tc, "accept", apr_socket_accept(&as, put, p));
    rv = apr_socket_addr_get(&la, APR_LOCAL, as);
    APR_ASSERT_SUCCESS(tc, "accepted socket's address", rv);
    ABTS_INT_EQUAL(tc, APR_UNIX, la->family);
    ABTS_INT_EQUAL(tc, AF_UNIX, la->sa.unx.sun_family);
    ABTS_STR_EQUAL(tc, name, la->sa.unx.sun_path);

    apr_socket_close(as);
    apr_socket_close(cs);
    apr_socket_close(ls);
}

/* The file of a bound socket is removed once: not by a second close, which
 * could be that of another socket by then, nor by a child process
 */
static void test_unix_file_removed_once(abts_case *tc, void *data)
{
    const char *name = apr_pstrcat(p, socket_name, "-once", NULL);
    apr_sockaddr_t *sa;
    apr_socket_t *s1, *s2;
    apr_finfo_t finfo;
    apr_status_t rv;

    apr_file_remove(name, p);
    rv = apr_sockaddr_info_get(&sa, name, APR_UNIX, 0, 0, p);
    APR_ASSERT_SUCCESS(tc, "AF_UNIX address", rv);
    rv = apr_socket_create(&s1, APR_UNIX, SOCK_STREAM, 0, p);
    APR_ASSERT_SUCCESS(tc, "first socket", rv);
    APR_ASSERT_SUCCESS(tc, "first bind", apr_socket_bind(s1, sa));
    APR_ASSERT_SUCCESS(tc, "first close", apr_socket_close(s1));
    rv = apr_socket_create(&s2, APR_UNIX, SOCK_STREAM, 0, p);
    APR_ASSERT_SUCCESS(tc, "second socket", rv);
    APR_ASSERT_SUCCESS(tc, "second bind", apr_socket_bind(s2, sa));
    apr_socket_close(s1);
    rv = apr_stat(&finfo, name, APR_FINFO_TYPE, p);
    ABTS_ASSERT(tc, "closing the first socket again keeps the file",
                rv == APR_SUCCESS || APR_STATUS_IS_INCOMPLETE(rv));

#if APR_HAS_FORK
    {
        apr_proc_t proc;

        APR_ASSERT_SUCCESS(tc, "inherit", apr_socket_inherit_set(s2));
        APR_ASSERT_SUCCESS(tc, "don't inherit", apr_socket_inherit_unset(s2));
        rv = apr_proc_fork(&proc, p);
        if (rv == APR_INCHILD) {
            apr_pool_cleanup_for_exec();
            _exit(0);
        }
        ABTS_INT_EQUAL(tc, APR_INPARENT, rv);
        wait_child(tc, &proc);
        rv = apr_stat(&finfo, name, APR_FINFO_TYPE, p);
        ABTS_ASSERT(tc, "a child's cleanup keeps the file",
                    rv == APR_SUCCESS || APR_STATUS_IS_INCOMPLETE(rv));
    }
#endif
    APR_ASSERT_SUCCESS(tc, "second close", apr_socket_close(s2));
    rv = apr_stat(&finfo, name, APR_FINFO_TYPE, p);
    ABTS_ASSERT(tc, "the file is removed", APR_STATUS_IS_ENOENT(rv));

#if APR_HAS_FORK
    /* The same for a socket from apr_os_sock_make(), bound afterwards */
    {
        apr_os_sock_info_t info;
        apr_os_sock_t fd;
        apr_proc_t proc;

        fd = socket(AF_UNIX, SOCK_STREAM, 0);
        memset(&info, 0, sizeof(info));
        info.os_sock = &fd;
        info.family = APR_UNIX;
        info.type = SOCK_STREAM;
        APR_ASSERT_SUCCESS(tc, "make", apr_os_sock_make(&s2, &info, p));
        APR_ASSERT_SUCCESS(tc, "bind", apr_socket_bind(s2, sa));
        rv = apr_proc_fork(&proc, p);
        if (rv == APR_INCHILD) {
            apr_pool_cleanup_for_exec();
            _exit(0);
        }
        ABTS_INT_EQUAL(tc, APR_INPARENT, rv);
        wait_child(tc, &proc);
        rv = apr_stat(&finfo, name, APR_FINFO_TYPE, p);
        ABTS_ASSERT(tc, "a child's cleanup keeps the made socket's file",
                    rv == APR_SUCCESS || APR_STATUS_IS_INCOMPLETE(rv));
        APR_ASSERT_SUCCESS(tc, "close", apr_socket_close(s2));
    }
#endif
}

/* An AF_UNIX address has its path's length (SUN_LEN()) and a NUL after it */
static void check_unix_addr(abts_case *tc, const char *what,
                            apr_sockaddr_t *sa, const char *path)
{
    apr_size_t len = strlen(path);
    char *ip, *msg;
    apr_status_t rv;

    msg = apr_psprintf(p, "%s: family", what);
    ABTS_ASSERT(tc, msg, sa->family == APR_UNIX);
    msg = apr_psprintf(p, "%s: salen %d", what, (int)sa->salen);
    ABTS_ASSERT(tc, msg, (apr_size_t)sa->salen
                         == APR_OFFSETOF(struct sockaddr_un, sun_path) + len);
    msg = apr_psprintf(p, "%s: ipaddr_len %d", what, sa->ipaddr_len);
    ABTS_ASSERT(tc, msg, (apr_size_t)sa->ipaddr_len == len);
    msg = apr_psprintf(p, "%s: NUL after the path", what);
    ABTS_ASSERT(tc, msg, ((char *)sa->ipaddr_ptr)[len] == '\0');
    rv = apr_sockaddr_ip_get(&ip, sa);
    APR_ASSERT_SUCCESS(tc, apr_psprintf(p, "%s: ip_get", what), rv);
    if (rv == APR_SUCCESS) {
        ABTS_STR_EQUAL(tc, path, ip);
    }
}

/* AF_UNIX addresses from APR, from the caller (with a salen short of the
 * path's NUL) or filling sun_path up have their path's length
 */
static void test_unix_addr_len(abts_case *tc, void *data)
{
    const apr_size_t off = APR_OFFSETOF(struct sockaddr_un, sun_path);
    apr_sockaddr_t *sa, *src, *cp, *ip, *la;
    apr_os_sock_info_t info;
    struct sockaddr_un un;
    apr_socket_t *made;
    apr_os_sock_t fd;
    char *full;
    apr_status_t rv;

    rv = apr_sockaddr_info_get(&sa, "/x-l", APR_UNIX, 0, 0, p);
    APR_ASSERT_SUCCESS(tc, "AF_UNIX address", rv);
    check_unix_addr(tc, "info_get", sa, "/x-l");

    /* The path with its NUL, salen set short of the NUL (simulating a
     * system's shorter length), garbage after the NUL
     */
    src = apr_pcalloc(p, sizeof(*src));
    src->pool = p;
    src->family = APR_UNIX;
    memset(&src->sa, 'X', sizeof(src->sa));
    src->sa.unx.sun_family = AF_UNIX;
    memcpy(src->sa.unx.sun_path, "/x-l", 5);
    src->salen = (apr_socklen_t)(off + 4);
    APR_ASSERT_SUCCESS(tc, "copy", apr_sockaddr_info_copy(&cp, src, p));
    check_unix_addr(tc, "copy of a path with a short salen", cp, "/x-l");
    ABTS_ASSERT(tc, "the copy equals the path's address",
                apr_sockaddr_equal(cp, sa));

    /* A path of an IPv4 address's length is not that address */
    rv = apr_sockaddr_info_get(&ip, "47.120.45.108", APR_INET, 0, 0, p);
    APR_ASSERT_SUCCESS(tc, "IPv4 address", rv);
    ABTS_ASSERT(tc, "an AF_UNIX path is not an IPv4 address",
                !apr_sockaddr_equal(sa, ip) && !apr_sockaddr_equal(ip, sa));

    /* A path filling sun_path up, no NUL, from apr_os_sock_make() */
    full = apr_palloc(p, sizeof(un.sun_path) + 1);
    memset(full, 'x', sizeof(un.sun_path));
    full[0] = '/';
    full[sizeof(un.sun_path)] = '\0';
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    memcpy(un.sun_path, full, sizeof(un.sun_path));
    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    ABTS_ASSERT(tc, "AF_UNIX socket", fd != (apr_os_sock_t)-1);
    memset(&info, 0, sizeof(info));
    info.os_sock = &fd;
    info.local = (struct sockaddr *)&un;
    info.family = APR_UNIX;
    info.type = SOCK_STREAM;
    APR_ASSERT_SUCCESS(tc, "make", apr_os_sock_make(&made, &info, p));
    rv = apr_socket_addr_get(&la, APR_LOCAL, made);
    APR_ASSERT_SUCCESS(tc, "made socket's address", rv);
    check_unix_addr(tc, "full sun_path", la, full);
    APR_ASSERT_SUCCESS(tc, "copy", apr_sockaddr_info_copy(&cp, la, p));
    check_unix_addr(tc, "copy of a full sun_path", cp, full);
    APR_ASSERT_SUCCESS(tc, "close", apr_socket_close(made));
}

/* One address receiving from a peer with a long path, then a short one, then
 * an unnamed one has each one's address only
 */
static void test_unix_reused_from(abts_case *tc, void *data)
{
    const char *srv = apr_pstrcat(p, socket_name, "-from", NULL);
    const char *names[3];
    apr_sockaddr_t *sa, *ca, *la, from;
    apr_socket_t *rs, *ss;
    apr_size_t len;
    char buf[8];
    apr_status_t rv;
    int i;

    names[0] = apr_pstrcat(p, socket_name, "-longer", NULL);
    names[1] = apr_pstrcat(p, socket_name, "-l", NULL);
    names[2] = NULL; /* unnamed */
    rv = apr_socket_create(&rs, APR_UNIX, SOCK_DGRAM, 0, p);
    if (rv != APR_SUCCESS) {
        ABTS_NOT_IMPL(tc, "no AF_UNIX datagrams here");
        return;
    }
    apr_file_remove(srv, p);
    rv = apr_sockaddr_info_get(&sa, srv, APR_UNIX, 0, 0, p);
    APR_ASSERT_SUCCESS(tc, "receiver's address", rv);
    APR_ASSERT_SUCCESS(tc, "receiver's bind", apr_socket_bind(rs, sa));

    /* Not NUL-filled, as an address on the stack */
    memset(&from, 'X', sizeof(from));
    from.pool = p;
    for (i = 0; i < 3; i++) {
        rv = apr_socket_create(&ss, APR_UNIX, SOCK_DGRAM, 0, p);
        APR_ASSERT_SUCCESS(tc, "sender's socket", rv);
        if (names[i]) {
            apr_file_remove(names[i], p);
            rv = apr_sockaddr_info_get(&ca, names[i], APR_UNIX, 0, 0, p);
            APR_ASSERT_SUCCESS(tc, "sender's address", rv);
            APR_ASSERT_SUCCESS(tc, "sender's bind", apr_socket_bind(ss, ca));
        }
        rv = apr_socket_addr_get(&la, APR_LOCAL, ss);
        APR_ASSERT_SUCCESS(tc, "sender's own address", rv);
        check_unix_addr(tc, "sender", la, names[i] ? names[i] : "");

        len = 1;
        APR_ASSERT_SUCCESS(tc, "send", apr_socket_sendto(ss, sa, 0, "x", &len));
        len = sizeof(buf);
        rv = apr_socket_recvfrom(&from, rs, 0, buf, &len);
        APR_ASSERT_SUCCESS(tc, "receive", rv);
        check_unix_addr(tc, "from", &from, names[i] ? names[i] : "");
        ABTS_ASSERT(tc, "from is the sender's address",
                    apr_sockaddr_equal(&from, la));
        APR_ASSERT_SUCCESS(tc, "sender's close", apr_socket_close(ss));
    }
    APR_ASSERT_SUCCESS(tc, "receiver's close", apr_socket_close(rs));
}

/* A caller's AF_UNIX address, whose sun_path is edited with salen, ipaddr_len
 * and hostname left alone, is the path in sun_path: APR reads it so, and
 * writes nothing in it
 */
static void test_unix_caller_path(abts_case *tc, const char *what,
                                  const char *base, const char *path)
{
    apr_sockaddr_t *edited, *fresh, *cp, *la, saved;
    apr_socket_t *ls, *cs;
    apr_status_t rv;
    char *ip, *msg;

    apr_file_remove(base, p);
    apr_file_remove(path, p);
    rv = apr_sockaddr_info_get(&edited, base, APR_UNIX, 0, 0, p);
    APR_ASSERT_SUCCESS(tc, "caller's address", rv);
    ABTS_ASSERT(tc, "the path fits", strlen(path) < sizeof(edited->sa.unx.sun_path));
    strcpy(edited->sa.unx.sun_path, path);
    rv = apr_sockaddr_info_get(&fresh, path, APR_UNIX, 0, 0, p);
    APR_ASSERT_SUCCESS(tc, "fresh address", rv);
    memcpy(&saved, edited, sizeof(saved));

    /* Not what APR made: its salen and ipaddr_len are the base's */
    msg = apr_psprintf(p, "%s: bind", what);
    rv = apr_socket_create(&ls, APR_UNIX, SOCK_STREAM, 0, p);
    APR_ASSERT_SUCCESS(tc, "listener", rv);
    APR_ASSERT_SUCCESS(tc, msg, apr_socket_bind(ls, edited));
    APR_ASSERT_SUCCESS(tc, "listen", apr_socket_listen(ls, 2));
    ABTS_ASSERT(tc, "bind leaves the caller's address alone",
                memcmp(&saved, edited, sizeof(saved)) == 0);
    rv = apr_socket_addr_get(&la, APR_LOCAL, ls);
    APR_ASSERT_SUCCESS(tc, "listener's address", rv);
    check_unix_addr(tc, apr_pstrcat(p, what, ": bound", NULL), la, path);

    /* Both a fresh address and the edited one reach the listener */
    rv = apr_socket_create(&cs, APR_UNIX, SOCK_STREAM, 0, p);
    APR_ASSERT_SUCCESS(tc, "client", rv);
    msg = apr_psprintf(p, "%s: connect with a fresh address", what);
    APR_ASSERT_SUCCESS(tc, msg, apr_socket_connect(cs, fresh));
    APR_ASSERT_SUCCESS(tc, "client close", apr_socket_close(cs));
    rv = apr_socket_create(&cs, APR_UNIX, SOCK_STREAM, 0, p);
    APR_ASSERT_SUCCESS(tc, "client", rv);
    msg = apr_psprintf(p, "%s: connect", what);
    APR_ASSERT_SUCCESS(tc, msg, apr_socket_connect(cs, edited));
    ABTS_ASSERT(tc, "connect leaves the caller's address alone",
                memcmp(&saved, edited, sizeof(saved)) == 0);
    APR_ASSERT_SUCCESS(tc, "client close", apr_socket_close(cs));
    APR_ASSERT_SUCCESS(tc, "listener close", apr_socket_close(ls));
    apr_file_remove(path, p);

    /* And the edited address as the one connected to, a fresh one bound */
    rv = apr_socket_create(&ls, APR_UNIX, SOCK_STREAM, 0, p);
    APR_ASSERT_SUCCESS(tc, "listener", rv);
    APR_ASSERT_SUCCESS(tc, "bind fresh", apr_socket_bind(ls, fresh));
    APR_ASSERT_SUCCESS(tc, "listen", apr_socket_listen(ls, 1));
    rv = apr_socket_create(&cs, APR_UNIX, SOCK_STREAM, 0, p);
    APR_ASSERT_SUCCESS(tc, "client", rv);
    msg = apr_psprintf(p, "%s: connect to a fresh bind", what);
    APR_ASSERT_SUCCESS(tc, msg, apr_socket_connect(cs, edited));
    APR_ASSERT_SUCCESS(tc, "client close", apr_socket_close(cs));
    APR_ASSERT_SUCCESS(tc, "listener close", apr_socket_close(ls));
    apr_file_remove(path, p);

    /* ip_get, equal and info_copy go by the path */
    rv = apr_sockaddr_ip_get(&ip, edited);
    APR_ASSERT_SUCCESS(tc, "ip_get", rv);
    ABTS_STR_EQUAL(tc, path, ip);
    ABTS_ASSERT(tc, "equal to a fresh address",
                apr_sockaddr_equal(edited, fresh)
                && apr_sockaddr_equal(fresh, edited));
    rv = apr_sockaddr_info_copy(&cp, edited, p);
    APR_ASSERT_SUCCESS(tc, "copy", rv);
    check_unix_addr(tc, apr_pstrcat(p, what, ": copy", NULL), cp, path);
    ABTS_ASSERT(tc, "the copy equals", apr_sockaddr_equal(cp, edited));
    ABTS_ASSERT(tc, "ip_get, equal and copy leave the caller's address alone",
                memcmp(&saved, edited, sizeof(saved)) == 0);
}

static void test_unix_edited_longer(abts_case *tc, void *data)
{
    test_unix_caller_path(tc, "longer",
                          apr_pstrcat(p, socket_name, "-e", NULL),
                          apr_pstrcat(p, socket_name, "-edited-longer", NULL));
}

static void test_unix_edited_shorter(abts_case *tc, void *data)
{
    test_unix_caller_path(tc, "shorter",
                          apr_pstrcat(p, socket_name, "-edited-base-long", NULL),
                          apr_pstrcat(p, socket_name, "-s", NULL));
}

/* A path filling sun_path (no NUL, an address the caller built) is kept
 * whole by a copy, and read whole by ip_get, equal and, where the system
 * allows such a path, bind and connect
 */
static void test_unix_edited_full(abts_case *tc, void *data)
{
    apr_sockaddr_t *sa, *cp, saved;
    apr_socket_t *ls, *cs;
    apr_size_t len, size;
    const char *dir;
    char *full, *ip;
    apr_status_t rv;

    rv = apr_temp_dir_get(&dir, p);
    APR_ASSERT_SUCCESS(tc, "temp dir", rv);
    rv = apr_sockaddr_info_get(&sa, "/x", APR_UNIX, 0, 0, p);
    APR_ASSERT_SUCCESS(tc, "caller's address", rv);
    size = sizeof(sa->sa.unx.sun_path);
    len = strlen(dir);
    if (len + 2 > size) {
        ABTS_NOT_IMPL(tc, "temp dir too long for a full sun_path");
        return;
    }
    full = apr_palloc(p, size + 1);
    memcpy(full, dir, len);
    full[len] = '/';
    memset(full + len + 1, 'y', size - len - 1);
    full[size] = '\0';
    memcpy(sa->sa.unx.sun_path, full, size);
    /* No NUL right past the path either (the union has room there) */
    ((char *)&sa->sa)[APR_OFFSETOF(struct sockaddr_un, sun_path) + size] = 'z';
    memcpy(&saved, sa, sizeof(saved));

    rv = apr_sockaddr_info_copy(&cp, sa, p);
    APR_ASSERT_SUCCESS(tc, "copy", rv);
    check_unix_addr(tc, "copy of a full path", cp, full);
    ABTS_ASSERT(tc, "the copy's path is NUL-terminated",
                ((char *)&cp->sa)[APR_OFFSETOF(struct sockaddr_un, sun_path) + size] == '\0');
    rv = apr_sockaddr_ip_get(&ip, sa);
    APR_ASSERT_SUCCESS(tc, "ip_get", rv);
    ABTS_STR_EQUAL(tc, full, ip);
    ABTS_ASSERT(tc, "equal to its copy", apr_sockaddr_equal(sa, cp)
                                         && apr_sockaddr_equal(cp, sa));
    ABTS_ASSERT(tc, "the caller's address is left alone",
                memcmp(&saved, sa, sizeof(saved)) == 0);

    apr_file_remove(full, p);
    rv = apr_socket_create(&ls, APR_UNIX, SOCK_STREAM, 0, p);
    APR_ASSERT_SUCCESS(tc, "listener", rv);
    rv = apr_socket_bind(ls, sa);
    if (rv != APR_SUCCESS) {
        apr_socket_close(ls);
        ABTS_NOT_IMPL(tc, "no AF_UNIX path filling sun_path here");
        return;
    }
    APR_ASSERT_SUCCESS(tc, "listen", apr_socket_listen(ls, 1));
    rv = apr_socket_create(&cs, APR_UNIX, SOCK_STREAM, 0, p);
    APR_ASSERT_SUCCESS(tc, "client", rv);
    APR_ASSERT_SUCCESS(tc, "connect", apr_socket_connect(cs, sa));
    ABTS_ASSERT(tc, "bind and connect leave the caller's address alone",
                memcmp(&saved, sa, sizeof(saved)) == 0);
    APR_ASSERT_SUCCESS(tc, "client close", apr_socket_close(cs));
    APR_ASSERT_SUCCESS(tc, "listener close", apr_socket_close(ls));
    apr_file_remove(full, p);
}

/* A hand-built AF_UNIX address (family, sun_family and path only, as a caller
 * may fill it: no ipaddr_ptr, no salen) is read by its path, also when
 * connecting to the listener bound from the same path
 */
static void test_unix_hand_built(abts_case *tc, void *data)
{
    const char *path = apr_pstrcat(p, socket_name, "-hand", NULL);
    apr_sockaddr_t *sa, *hand, *remote;
    apr_socket_t *ls, *cs;
    apr_status_t rv;
    char *ip;

    apr_file_remove(path, p);
    rv = apr_sockaddr_info_get(&sa, path, APR_UNIX, 0, 0, p);
    APR_ASSERT_SUCCESS(tc, "listener's address", rv);
    ABTS_ASSERT(tc, "the path fits", strlen(path) < sizeof(hand->sa.unx.sun_path));
    hand = apr_pcalloc(p, sizeof(*hand));
    hand->pool = p;
    hand->family = APR_UNIX;
    hand->sa.unx.sun_family = AF_UNIX;
    strcpy(hand->sa.unx.sun_path, path);

    rv = apr_socket_create(&ls, APR_UNIX, SOCK_STREAM, 0, p);
    APR_ASSERT_SUCCESS(tc, "listener", rv);
    APR_ASSERT_SUCCESS(tc, "bind", apr_socket_bind(ls, sa));
    APR_ASSERT_SUCCESS(tc, "listen", apr_socket_listen(ls, 1));
    rv = apr_socket_create(&cs, APR_UNIX, SOCK_STREAM, 0, p);
    APR_ASSERT_SUCCESS(tc, "client", rv);
    APR_ASSERT_SUCCESS(tc, "connect", apr_socket_connect(cs, hand));
    rv = apr_socket_addr_get(&remote, APR_REMOTE, cs);
    APR_ASSERT_SUCCESS(tc, "remote address", rv);
    check_unix_addr(tc, "remote", remote, path);
    APR_ASSERT_SUCCESS(tc, "ip_get", apr_sockaddr_ip_get(&ip, remote));
    ABTS_STR_EQUAL(tc, path, ip);
    APR_ASSERT_SUCCESS(tc, "client close", apr_socket_close(cs));
    APR_ASSERT_SUCCESS(tc, "listener close", apr_socket_close(ls));
    apr_file_remove(path, p);
}
#endif

abts_suite *testsock(abts_suite *suite)
{
    suite = ADD_SUITE(suite)
    socket_name = IPV4_SOCKET_NAME;
    abts_run_test(suite, test_addr_info, NULL);
    abts_run_test(suite, test_addr_parse, NULL);
    abts_run_test(suite, test_addr_copy, NULL);
    abts_run_test(suite, test_addr_unix_path, NULL);
    abts_run_test(suite, test_serv_by_name, NULL);
    abts_run_test(suite, test_create_bind_listen, NULL);
    abts_run_test(suite, test_send, NULL);
    abts_run_test(suite, test_recv, NULL);
    abts_run_test(suite, test_atreadeof, NULL);
    abts_run_test(suite, test_timeout, NULL);
    abts_run_test(suite, test_print_addr, NULL);
    abts_run_test(suite, test_get_addr, NULL);
    abts_run_test(suite, test_wait, NULL);
    abts_run_test(suite, test_wait_connect_failed, NULL);
    abts_run_test(suite, test_addr_own_copy, NULL);
    abts_run_test(suite, test_socket_pair, NULL);
    abts_run_test(suite, test_udp_connect_any, NULL);
#if APR_HAS_SENDFILE
    abts_run_test(suite, test_sendfile_uncorked, NULL);
#endif
#ifdef WIN32
    abts_run_test(suite, test_wait_urgent, NULL);
#endif
    abts_run_test(suite, test_nonblock_inheritance, NULL);
    abts_run_test(suite, test_freebind, NULL);
    abts_run_test(suite, test_zone, NULL);
    abts_run_test(suite, test_addr_wrong_salen, NULL);
    abts_run_test(suite, test_connect_wrong_salen, NULL);
    abts_run_test(suite, test_connect_wrong_salen6, NULL);
    abts_run_test(suite, test_small_sockaddr, NULL);
#if APR_HAVE_SOCKADDR_UN
    if (unix_sockets_supported()) {
        socket_name = unix_socket_name();
        socket_type = APR_UNIX;
        /* in case AF_UNIX socket exists from a previous run: */
        apr_file_remove(socket_name, p);
        abts_run_test(suite, test_create_bind_listen, NULL);
        abts_run_test(suite, test_send, NULL);
        abts_run_test(suite, test_recv, NULL);
        abts_run_test(suite, test_timeout, NULL);
        abts_run_test(suite, test_wait, NULL);
        abts_run_test(suite, test_addr_own_copy, NULL);
        abts_run_test(suite, test_unix_keep_file, NULL);
        abts_run_test(suite, test_unix_bound_client, NULL);
        abts_run_test(suite, test_unix_path_too_long, NULL);
        abts_run_test(suite, test_unix_unnamed_bound, NULL);
        abts_run_test(suite, test_unix_full_path_peer, NULL);
        abts_run_test(suite, test_unix_shorter_path_peer, NULL);
        abts_run_test(suite, test_unix_os_sock_put, NULL);
        abts_run_test(suite, test_unix_file_removed_once, NULL);
        abts_run_test(suite, test_unix_addr_len, NULL);
        abts_run_test(suite, test_unix_reused_from, NULL);
        abts_run_test(suite, test_unix_edited_longer, NULL);
        abts_run_test(suite, test_unix_edited_shorter, NULL);
        abts_run_test(suite, test_unix_edited_full, NULL);
        abts_run_test(suite, test_unix_hand_built, NULL);
    }
    else {
        abts_run_test(suite, unix_sockets_not_impl, NULL);
    }
#endif
    return suite;
}

