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

#define UNIX_SOCKET_NAME    "/tmp/apr-socket"
#define IPV4_SOCKET_NAME    "127.0.0.1"
static char *socket_name = NULL;
static int   socket_type = APR_INET;

static void launch_child(abts_case *tc, apr_proc_t *proc, const char *arg1, apr_pool_t *p)
{
    apr_procattr_t *procattr;
    const char *args[4];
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
    args[3] = NULL;
    rv = apr_proc_create(proc, TESTBINPATH "sockchild" EXTENSION, args, NULL,
                         procattr, p);
    APR_ASSERT_SUCCESS(tc, "Couldn't launch program", rv);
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

    rv = apr_sockaddr_info_get(&sa, socket_name, socket_type, 38021, 0, p);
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

    launch_child(tc, &proc, "read", p);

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

    launch_child(tc, &proc, "write", p);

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

    launch_child(tc, &proc, "write", p);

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

    launch_child(tc, &proc, "close", p);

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

    launch_child(tc, &proc, "read", p);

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

    launch_child(tc, &proc, "write_after_delay", p);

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

        /* Should not match against copy without zone set. */
        rv = apr_sockaddr_info_get(&sa2, TEST_ZONE_ADDR, APR_INET6, 8080, 0, p);
        APR_ASSERT_SUCCESS(tc, "Problem generating sockaddr", rv);

        ABTS_INT_EQUAL(tc, 0, apr_sockaddr_equal(sa2, sa));
    }
#endif /* TEST_ZONE_NAME */
#endif /* APR_HAVE_IPV6 */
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
/* A connected pair of TCP sockets, over the loopback */
static apr_status_t tcp_pair(apr_socket_t **s1, apr_socket_t **s2)
{
    apr_sockaddr_t *sa;
    apr_socket_t *ls;
    apr_status_t rv;

    rv = apr_sockaddr_info_get(&sa, IPV4_SOCKET_NAME, APR_INET, 0, 0, p);
    if (rv == APR_SUCCESS) {
        rv = apr_socket_create(s1, sa->family, SOCK_STREAM, APR_PROTO_TCP, p);
    }
    if (rv == APR_SUCCESS) {
        rv = apr_socket_create(&ls, sa->family, SOCK_STREAM, APR_PROTO_TCP, p);
    }
    if (rv == APR_SUCCESS) {
        rv = apr_socket_bind(ls, sa);
    }
    if (rv == APR_SUCCESS) {
        rv = apr_socket_listen(ls, 1);
    }
    if (rv == APR_SUCCESS) {
        rv = apr_socket_addr_get(&sa, APR_LOCAL, ls);
    }
    if (rv == APR_SUCCESS) {
        rv = apr_socket_connect(*s1, sa);
    }
    if (rv == APR_SUCCESS) {
        rv = apr_socket_accept(s2, ls, p);
    }
    return rv;
}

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
        rv = tcp_pair(&s1, &s2);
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

#if APR_HAVE_IPV6
/* The same for an IPv6 listener */
static void test_inet6_os_sock_put(abts_case *tc, void *data)
{
    apr_socket_t *ls, *put = NULL, *cs, *as;
    apr_sockaddr_t *sa, *la;
    apr_os_sock_t fd;
    apr_status_t rv;

    rv = apr_sockaddr_info_get(&sa, "::1", APR_INET6, 0, 0, p);
    APR_ASSERT_SUCCESS(tc, "IPv6 address", rv);
    rv = apr_socket_create(&ls, APR_INET6, SOCK_STREAM, 0, p);
    if (rv != APR_SUCCESS) {
        ABTS_NOT_IMPL(tc, "no IPv6 sockets here");
        return;
    }
    rv = apr_socket_bind(ls, sa);
    if (rv != APR_SUCCESS) {
        apr_socket_close(ls);
        ABTS_NOT_IMPL(tc, "no IPv6 loopback here");
        return;
    }
    APR_ASSERT_SUCCESS(tc, "listen", apr_socket_listen(ls, 1));
    APR_ASSERT_SUCCESS(tc, "listener's address",
                       apr_socket_addr_get(&sa, APR_LOCAL, ls));
    apr_os_sock_get(&fd, ls);
    APR_ASSERT_SUCCESS(tc, "adopt", apr_os_sock_put(&put, &fd, p));
    rv = apr_socket_addr_get(&la, APR_LOCAL, put);
    APR_ASSERT_SUCCESS(tc, "adopted listener's address", rv);
    ABTS_INT_EQUAL(tc, APR_INET6, la->family);
    ABTS_INT_EQUAL(tc, sa->port, la->port);

    rv = apr_socket_create(&cs, APR_INET6, SOCK_STREAM, 0, p);
    APR_ASSERT_SUCCESS(tc, "client", rv);
    APR_ASSERT_SUCCESS(tc, "connect", apr_socket_connect(cs, sa));
    APR_ASSERT_SUCCESS(tc, "accept", apr_socket_accept(&as, put, p));
    rv = apr_socket_addr_get(&la, APR_LOCAL, as);
    APR_ASSERT_SUCCESS(tc, "accepted socket's address", rv);
    ABTS_INT_EQUAL(tc, APR_INET6, la->family);
    rv = apr_socket_addr_get(&la, APR_REMOTE, as);
    APR_ASSERT_SUCCESS(tc, "accepted socket's peer", rv);
    ABTS_INT_EQUAL(tc, APR_INET6, la->family);

    apr_socket_close(as);
    apr_socket_close(cs);
    apr_socket_close(ls);
}
#endif

#if APR_HAVE_SOCKADDR_UN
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
    apr_file_remove(name, p);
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
    apr_file_remove(name, p);
}
#endif

abts_suite *testsock(abts_suite *suite)
{
    suite = ADD_SUITE(suite)
    socket_name = IPV4_SOCKET_NAME;
    abts_run_test(suite, test_addr_info, NULL);
    abts_run_test(suite, test_addr_copy, NULL);
    abts_run_test(suite, test_serv_by_name, NULL);
    abts_run_test(suite, test_create_bind_listen, NULL);
    abts_run_test(suite, test_send, NULL);
    abts_run_test(suite, test_recv, NULL);
    abts_run_test(suite, test_atreadeof, NULL);
    abts_run_test(suite, test_timeout, NULL);
    abts_run_test(suite, test_print_addr, NULL);
    abts_run_test(suite, test_get_addr, NULL);
    abts_run_test(suite, test_udp_connect_any, NULL);
#if APR_HAS_SENDFILE
    abts_run_test(suite, test_sendfile_uncorked, NULL);
#endif
    abts_run_test(suite, test_nonblock_inheritance, NULL);
    abts_run_test(suite, test_freebind, NULL);
    abts_run_test(suite, test_zone, NULL);
#if APR_HAVE_IPV6
    abts_run_test(suite, test_inet6_os_sock_put, NULL);
#endif

#if APR_HAVE_SOCKADDR_UN
    socket_name = UNIX_SOCKET_NAME;
    socket_type = APR_UNIX;
    abts_run_test(suite, test_create_bind_listen, NULL);
    abts_run_test(suite, test_send, NULL);
    abts_run_test(suite, test_recv, NULL);
    abts_run_test(suite, test_timeout, NULL);
    abts_run_test(suite, test_unix_os_sock_put, NULL);
    abts_run_test(suite, test_unix_file_removed_once, NULL);
#endif
    return suite;
}

