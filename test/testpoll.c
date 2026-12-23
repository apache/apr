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

#if defined(WIN32) && !defined(FD_SETSIZE)
/* As poll/unix/select.c, for the limit of apr_poll() */
#define FD_SETSIZE 1024
#endif

#include "testutil.h"
#include "apr_strings.h"
#include "apr_atomic.h"
#include "apr_errno.h"
#include "apr_general.h"
#include "apr_lib.h"
#include "apr_network_io.h"
#include "apr_poll.h"
#include "apr_portable.h"
#include "apr_thread_proc.h"
#include "apr_atomic.h"
#include "apr_time.h"

#if APR_HAVE_UNISTD_H && !defined(WIN32)
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/resource.h>
#include <sys/select.h> /* FD_SETSIZE */
#endif
#if defined(__linux__)
#include "arch/unix/apr_private.h"
#include <sched.h>
#endif
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) \
    || defined(__OpenBSD__) || defined(__DragonFly__)
#include <sys/event.h> /* kqueue() for a descriptor with no write filter */
#define TEST_KQUEUE_FD 1
#endif
#ifndef HAVE_EPOLL_WAIT_RELIABLE_TIMEOUT
#define HAVE_EPOLL_WAIT_RELIABLE_TIMEOUT 0
#endif

#define SMALL_NUM_SOCKETS 3
/* We can't use 64 here, because some platforms *ahem* Solaris *ahem* have
 * a default limit of 64 open file descriptors per process.  If we use
 * 64, the test will fail even though the code is correct.
 */
#define LARGE_NUM_SOCKETS 50

static apr_socket_t *s[LARGE_NUM_SOCKETS];
static apr_sockaddr_t *sa[LARGE_NUM_SOCKETS];
static apr_pollset_t *pollset;
static apr_pollcb_t *pollcb;

/* ###: tests surrounded by ifdef OLD_POLL_INTERFACE either need to be
 * converted to use the pollset interface or removed. */

#ifdef OLD_POLL_INTERFACE
static apr_pollfd_t *pollarray;
static apr_pollfd_t *pollarray_large;
#endif

/* default_pollset_impl can be overridden temporarily to control
 * testcases which don't specify an implementation explicitly
 */
static int default_pollset_impl = APR_POLLSET_DEFAULT;

static void make_socket(apr_socket_t **sock, apr_sockaddr_t **sa,
                        apr_port_t port, apr_pool_t *p, abts_case *tc)
{
    apr_status_t rv;

    rv = apr_sockaddr_info_get(sa, "127.0.0.1", APR_UNSPEC, port, 0, p);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

    rv = apr_socket_create(sock, (*sa)->family, SOCK_DGRAM, 0, p);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

    rv = apr_socket_bind((*sock), (*sa));
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
}

#ifdef OLD_POLL_INTERFACE
static void check_sockets(const apr_pollfd_t *pollarray,
                          apr_socket_t **sockarray, int which, int pollin,
                          abts_case *tc)
{
    apr_status_t rv;
    apr_int16_t event;
    char *str;

    rv = apr_poll_revents_get(&event, sockarray[which],
                              (apr_pollfd_t *)pollarray);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    if (pollin) {
        str = apr_psprintf(p, "Socket %d not signalled when it should be",
                           which);
        ABTS_ASSERT(tc, str, event & APR_POLLIN);
    } else {
        str = apr_psprintf(p, "Socket %d signalled when it should not be",
                           which);
        ABTS_ASSERT(tc, str, !(event & APR_POLLIN));
    }
}
#endif

static void send_msg(apr_socket_t **sockarray, apr_sockaddr_t **sas, int which,
                     abts_case *tc)
{
    apr_size_t len = 5;
    apr_status_t rv;

    ABTS_PTR_NOTNULL(tc, sockarray[which]);

    rv = apr_socket_sendto(sockarray[which], sas[which], 0, "hello", &len);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_SIZE_EQUAL(tc, strlen("hello"), len);
}

static void recv_msg(apr_socket_t **sockarray, int which, apr_pool_t *p,
                     abts_case *tc)
{
    apr_size_t buflen = 5;
    char *buffer = apr_pcalloc(p, sizeof(char) * (buflen + 1));
    apr_sockaddr_t *recsa;
    apr_status_t rv;

    ABTS_PTR_NOTNULL(tc, sockarray[which]);

    apr_sockaddr_info_get(&recsa, "127.0.0.1", APR_UNSPEC, 7770, 0, p);

    rv = apr_socket_recvfrom(recsa, sockarray[which], 0, buffer, &buflen);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_SIZE_EQUAL(tc, strlen("hello"), buflen);
    ABTS_STR_EQUAL(tc, "hello", buffer);
}


static void create_all_sockets(abts_case *tc, void *data)
{
    int i;

    for (i = 0; i < LARGE_NUM_SOCKETS; i++){
        make_socket(&s[i], &sa[i], 7777 + i, p, tc);
    }
}

#ifdef OLD_POLL_INTERFACE
static void setup_small_poll(abts_case *tc, void *data)
{
    apr_status_t rv;
    int i;

    rv = apr_poll_setup(&pollarray, SMALL_NUM_SOCKETS, p);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

    for (i = 0; i < SMALL_NUM_SOCKETS;i++){
        ABTS_INT_EQUAL(tc, 0, pollarray[i].reqevents);
        ABTS_INT_EQUAL(tc, 0, pollarray[i].rtnevents);

        rv = apr_poll_socket_add(pollarray, s[i], APR_POLLIN);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
        ABTS_PTR_EQUAL(tc, s[i], pollarray[i].desc.s);
    }
}

static void setup_large_poll(abts_case *tc, void *data)
{
    apr_status_t rv;
    int i;

    rv = apr_poll_setup(&pollarray_large, LARGE_NUM_SOCKETS, p);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

    for (i = 0; i < LARGE_NUM_SOCKETS;i++){
        ABTS_INT_EQUAL(tc, 0, pollarray_large[i].reqevents);
        ABTS_INT_EQUAL(tc, 0, pollarray_large[i].rtnevents);

        rv = apr_poll_socket_add(pollarray_large, s[i], APR_POLLIN);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
        ABTS_PTR_EQUAL(tc, s[i], pollarray_large[i].desc.s);
    }
}

static void nomessage(abts_case *tc, void *data)
{
    apr_status_t rv;
    int srv = SMALL_NUM_SOCKETS;

    rv = apr_poll(pollarray, SMALL_NUM_SOCKETS, &srv, 2 * APR_USEC_PER_SEC);
    ABTS_INT_EQUAL(tc, 1, APR_STATUS_IS_TIMEUP(rv));
    check_sockets(pollarray, s, 0, 0, tc);
    check_sockets(pollarray, s, 1, 0, tc);
    check_sockets(pollarray, s, 2, 0, tc);
}

static void send_2(abts_case *tc, void *data)
{
    apr_status_t rv;
    int srv = SMALL_NUM_SOCKETS;

    send_msg(s, sa, 2, tc);

    rv = apr_poll(pollarray, SMALL_NUM_SOCKETS, &srv, 2 * APR_USEC_PER_SEC);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    check_sockets(pollarray, s, 0, 0, tc);
    check_sockets(pollarray, s, 1, 0, tc);
    check_sockets(pollarray, s, 2, 1, tc);
}

static void recv_2_send_1(abts_case *tc, void *data)
{
    apr_status_t rv;
    int srv = SMALL_NUM_SOCKETS;

    recv_msg(s, 2, p, tc);
    send_msg(s, sa, 1, tc);

    rv = apr_poll(pollarray, SMALL_NUM_SOCKETS, &srv, 2 * APR_USEC_PER_SEC);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    check_sockets(pollarray, s, 0, 0, tc);
    check_sockets(pollarray, s, 1, 1, tc);
    check_sockets(pollarray, s, 2, 0, tc);
}

static void send_2_signaled_1(abts_case *tc, void *data)
{
    apr_status_t rv;
    int srv = SMALL_NUM_SOCKETS;

    send_msg(s, sa, 2, tc);

    rv = apr_poll(pollarray, SMALL_NUM_SOCKETS, &srv, 2 * APR_USEC_PER_SEC);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    check_sockets(pollarray, s, 0, 0, tc);
    check_sockets(pollarray, s, 1, 1, tc);
    check_sockets(pollarray, s, 2, 1, tc);
}

static void recv_1_send_0(abts_case *tc, void *data)
{
    apr_status_t rv;
    int srv = SMALL_NUM_SOCKETS;

    recv_msg(s, 1, p, tc);
    send_msg(s, sa, 0, tc);

    rv = apr_poll(pollarray, SMALL_NUM_SOCKETS, &srv, 2 * APR_USEC_PER_SEC);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    check_sockets(pollarray, s, 0, 1, tc);
    check_sockets(pollarray, s, 1, 0, tc);
    check_sockets(pollarray, s, 2, 1, tc);
}

static void clear_all_signalled(abts_case *tc, void *data)
{
    apr_status_t rv;
    int srv = SMALL_NUM_SOCKETS;

    recv_msg(s, 0, p, tc);
    recv_msg(s, 2, p, tc);

    rv = apr_poll(pollarray, SMALL_NUM_SOCKETS, &srv, 2 * APR_USEC_PER_SEC);
    ABTS_INT_EQUAL(tc, 1, APR_STATUS_IS_TIMEUP(rv));
    check_sockets(pollarray, s, 0, 0, tc);
    check_sockets(pollarray, s, 1, 0, tc);
    check_sockets(pollarray, s, 2, 0, tc);
}

static void send_large_pollarray(abts_case *tc, void *data)
{
    apr_status_t rv;
    int lrv = LARGE_NUM_SOCKETS;
    int i;

    send_msg(s, sa, LARGE_NUM_SOCKETS - 1, tc);

    rv = apr_poll(pollarray_large, LARGE_NUM_SOCKETS, &lrv,
                  2 * APR_USEC_PER_SEC);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

    for (i = 0; i < LARGE_NUM_SOCKETS; i++) {
        if (i == (LARGE_NUM_SOCKETS - 1)) {
            check_sockets(pollarray_large, s, i, 1, tc);
        }
        else {
            check_sockets(pollarray_large, s, i, 0, tc);
        }
    }
}

static void recv_large_pollarray(abts_case *tc, void *data)
{
    apr_status_t rv;
    int lrv = LARGE_NUM_SOCKETS;
    int i;

    recv_msg(s, LARGE_NUM_SOCKETS - 1, p, tc);

    rv = apr_poll(pollarray_large, LARGE_NUM_SOCKETS, &lrv,
                  2 * APR_USEC_PER_SEC);
    ABTS_INT_EQUAL(tc, 1, APR_STATUS_IS_TIMEUP(rv));

    for (i = 0; i < LARGE_NUM_SOCKETS; i++) {
        check_sockets(pollarray_large, s, i, 0, tc);
    }
}
#endif

static void setup_pollset(abts_case *tc, void *data)
{
    apr_status_t rv;
    rv = apr_pollset_create_ex(&pollset, LARGE_NUM_SOCKETS, p, 0,
                               default_pollset_impl);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    if (rv == APR_SUCCESS && default_pollset_impl != APR_POLLSET_DEFAULT) {
        ABTS_INT_EQUAL(tc, default_pollset_impl,
                       apr_pollset_method_get(pollset));
    }
}

static void multi_event_pollset(abts_case *tc, void *data)
{
    apr_status_t rv;
    apr_pollfd_t socket_pollfd;
    int lrv;
    const apr_pollfd_t *descs = NULL;

    ABTS_PTR_NOTNULL(tc, s[0]);
    socket_pollfd.desc_type = APR_POLL_SOCKET;
    socket_pollfd.reqevents = APR_POLLIN | APR_POLLOUT;
    socket_pollfd.desc.s = s[0];
    socket_pollfd.client_data = s[0];
    rv = apr_pollset_add(pollset, &socket_pollfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

    send_msg(s, sa, 0, tc);

    rv = apr_pollset_poll(pollset, -1, &lrv, &descs);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    if (lrv == 1) {
        int ev = descs[0].rtnevents;
        ABTS_PTR_EQUAL(tc, s[0], descs[0].desc.s);
        ABTS_PTR_EQUAL(tc, s[0],  descs[0].client_data);
        ABTS_ASSERT(tc, "either or both of APR_POLLIN, APR_POLLOUT returned",
                    ((ev & APR_POLLIN) != 0) || ((ev & APR_POLLOUT) != 0));
    }
    else if (lrv == 2) {
        ABTS_PTR_EQUAL(tc, s[0], descs[0].desc.s);
        ABTS_PTR_EQUAL(tc, s[0], descs[0].client_data);
        ABTS_PTR_EQUAL(tc, s[0], descs[1].desc.s);
        ABTS_PTR_EQUAL(tc, s[0], descs[1].client_data);
        ABTS_ASSERT(tc, "returned events incorrect",
                    ((descs[0].rtnevents | descs[1].rtnevents)
                     == (APR_POLLIN | APR_POLLOUT))
                    && descs[0].rtnevents != descs[1].rtnevents);
    }
    else {
        ABTS_ASSERT(tc, "either one or two events returned",
                    lrv == 1 || lrv == 2);
    }

    recv_msg(s, 0, p, tc);

    rv = apr_pollset_poll(pollset, 0, &lrv, &descs);
    ABTS_INT_EQUAL(tc, 0, APR_STATUS_IS_TIMEUP(rv));
    ABTS_INT_EQUAL(tc, 1, lrv);
    ABTS_PTR_EQUAL(tc, s[0], descs[0].desc.s);
    ABTS_INT_EQUAL(tc, APR_POLLOUT, descs[0].rtnevents);
    ABTS_PTR_EQUAL(tc, s[0],  descs[0].client_data);

    rv = apr_pollset_remove(pollset, &socket_pollfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
}

static void add_sockets_pollset(abts_case *tc, void *data)
{
    apr_status_t rv;
    int i;

    for (i = 0; i < LARGE_NUM_SOCKETS;i++){
        apr_pollfd_t socket_pollfd;

        ABTS_PTR_NOTNULL(tc, s[i]);

        socket_pollfd.desc_type = APR_POLL_SOCKET;
        socket_pollfd.reqevents = APR_POLLIN;
        socket_pollfd.desc.s = s[i];
        socket_pollfd.client_data = s[i];
        rv = apr_pollset_add(pollset, &socket_pollfd);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    }
}

static void nomessage_pollset(abts_case *tc, void *data)
{
    apr_status_t rv;
    int lrv;
    const apr_pollfd_t *descs = NULL;

    rv = apr_pollset_poll(pollset, 0, &lrv, &descs);
    ABTS_INT_EQUAL(tc, 1, APR_STATUS_IS_TIMEUP(rv));
    ABTS_INT_EQUAL(tc, 0, lrv);
    ABTS_PTR_EQUAL(tc, NULL, descs);
}

static void send0_pollset(abts_case *tc, void *data)
{
    apr_status_t rv;
    const apr_pollfd_t *descs = NULL;
    int num;

    send_msg(s, sa, 0, tc);
    rv = apr_pollset_poll(pollset, -1, &num, &descs);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 1, num);
    ABTS_PTR_NOTNULL(tc, descs);

    ABTS_PTR_EQUAL(tc, s[0], descs[0].desc.s);
    ABTS_PTR_EQUAL(tc, s[0], descs[0].client_data);
}

static void recv0_pollset(abts_case *tc, void *data)
{
    apr_status_t rv;
    int lrv;
    const apr_pollfd_t *descs = NULL;

    recv_msg(s, 0, p, tc);
    rv = apr_pollset_poll(pollset, 0, &lrv, &descs);
    ABTS_INT_EQUAL(tc, 1, APR_STATUS_IS_TIMEUP(rv));
    ABTS_INT_EQUAL(tc, 0, lrv);
    ABTS_PTR_EQUAL(tc, NULL, descs);
}

static void send_middle_pollset(abts_case *tc, void *data)
{
    apr_status_t rv;
    const apr_pollfd_t *descs = NULL;
    int num;

    send_msg(s, sa, 2, tc);
    send_msg(s, sa, 5, tc);
    rv = apr_pollset_poll(pollset, -1, &num, &descs);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_PTR_NOTNULL(tc, descs);
    ABTS_ASSERT(tc, "either one or two events returned",
                num == 1 || num == 2);

    /* The poll might only see the first sent message, in which
     * case we just don't bother checking this assertion */
    if (num == 2) {
        ABTS_ASSERT(tc, "Incorrect socket in result set",
                    ((descs[0].desc.s == s[2]) && (descs[1].desc.s == s[5])) ||
                    ((descs[0].desc.s == s[5]) && (descs[1].desc.s == s[2])));
    }
}

static void clear_middle_pollset(abts_case *tc, void *data)
{
    apr_status_t rv;
    int lrv;
    const apr_pollfd_t *descs = NULL;

    recv_msg(s, 2, p, tc);
    recv_msg(s, 5, p, tc);

    rv = apr_pollset_poll(pollset, 0, &lrv, &descs);
    ABTS_INT_EQUAL(tc, 1, APR_STATUS_IS_TIMEUP(rv));
    ABTS_INT_EQUAL(tc, 0, lrv);
    ABTS_PTR_EQUAL(tc, NULL, descs);
}

static void send_last_pollset(abts_case *tc, void *data)
{
    apr_status_t rv;
    const apr_pollfd_t *descs = NULL;
    int num;

    send_msg(s, sa, LARGE_NUM_SOCKETS - 1, tc);
    rv = apr_pollset_poll(pollset, -1, &num, &descs);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 1, num);
    ABTS_PTR_NOTNULL(tc, descs);

    ABTS_PTR_EQUAL(tc, s[LARGE_NUM_SOCKETS - 1], descs[0].desc.s);
    ABTS_PTR_EQUAL(tc, s[LARGE_NUM_SOCKETS - 1], descs[0].client_data);
}

static void clear_last_pollset(abts_case *tc, void *data)
{
    apr_status_t rv;
    int lrv;
    const apr_pollfd_t *descs = NULL;

    recv_msg(s, LARGE_NUM_SOCKETS - 1, p, tc);

    rv = apr_pollset_poll(pollset, 0, &lrv, &descs);
    ABTS_INT_EQUAL(tc, 1, APR_STATUS_IS_TIMEUP(rv));
    ABTS_INT_EQUAL(tc, 0, lrv);
    ABTS_PTR_EQUAL(tc, NULL, descs);
}

static void close_all_sockets(abts_case *tc, void *data)
{
    apr_status_t rv;
    int i;

    for (i = 0; i < LARGE_NUM_SOCKETS; i++){
        rv = apr_socket_close(s[i]);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    }
}

static void pollset_remove(abts_case *tc, void *data)
{
    apr_status_t rv;
    apr_pollset_t *pollset;
    const apr_pollfd_t *hot_files;
    apr_pollfd_t pfd;
    apr_int32_t num;

    rv = apr_pollset_create_ex(&pollset, 5, p, 0,
                               default_pollset_impl);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

    pfd.p = p;
    pfd.desc_type = APR_POLL_SOCKET;
    pfd.reqevents = APR_POLLOUT;

    pfd.desc.s = s[0];
    pfd.client_data = (void *)1;
    rv = apr_pollset_add(pollset, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

    pfd.desc.s = s[1];
    pfd.client_data = (void *)2;
    rv = apr_pollset_add(pollset, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

    pfd.desc.s = s[2];
    pfd.client_data = (void *)3;
    rv = apr_pollset_add(pollset, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

    pfd.desc.s = s[3];
    pfd.client_data = (void *)4;
    rv = apr_pollset_add(pollset, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

    rv = apr_pollset_poll(pollset, 1000, &num, &hot_files);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 4, num);

    /* now remove the pollset element referring to desc s[1] */
    pfd.desc.s = s[1];
    pfd.client_data = (void *)999; /* not used on this call */
    rv = apr_pollset_remove(pollset, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

    /* this time only three should match */
    rv = apr_pollset_poll(pollset, 1000, &num, &hot_files);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 3, num);
    ABTS_PTR_EQUAL(tc, (void *)1, hot_files[0].client_data);
    ABTS_PTR_EQUAL(tc, s[0], hot_files[0].desc.s);
    ABTS_PTR_EQUAL(tc, (void *)3, hot_files[1].client_data);
    ABTS_PTR_EQUAL(tc, s[2], hot_files[1].desc.s);
    ABTS_PTR_EQUAL(tc, (void *)4, hot_files[2].client_data);
    ABTS_PTR_EQUAL(tc, s[3], hot_files[2].desc.s);

    /* now remove the pollset elements referring to desc s[2] */
    pfd.desc.s = s[2];
    pfd.client_data = (void *)999; /* not used on this call */
    rv = apr_pollset_remove(pollset, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

    /* this time only two should match */
    rv = apr_pollset_poll(pollset, 1000, &num, &hot_files);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 2, num);
    ABTS_ASSERT(tc, "Incorrect socket in result set",
            ((hot_files[0].desc.s == s[0]) && (hot_files[1].desc.s == s[3]))  ||
            ((hot_files[0].desc.s == s[3]) && (hot_files[1].desc.s == s[0])));
    ABTS_ASSERT(tc, "Incorrect client data in result set",
            ((hot_files[0].client_data == (void *)1) &&
             (hot_files[1].client_data == (void *)4)) ||
            ((hot_files[0].client_data == (void *)4) &&
             (hot_files[1].client_data == (void *)1)));
}

#define POLLCB_PREREQ \
    do { \
        if (pollcb == NULL) { \
            ABTS_NOT_IMPL(tc, "pollcb interface not supported"); \
            return; \
        } \
    } while (0)

static void setup_pollcb(abts_case *tc, void *data)
{
    apr_status_t rv;
    rv = apr_pollcb_create_ex(&pollcb, LARGE_NUM_SOCKETS, p, 0,
                              default_pollset_impl);
    if (rv == APR_ENOTIMPL) {
        pollcb = NULL;
        ABTS_NOT_IMPL(tc, "pollcb interface not supported");
    }
    else {
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    }
}

typedef struct pollcb_baton_t {
    abts_case *tc;
    int count;
} pollcb_baton_t;

static apr_status_t trigger_pollcb_cb(void *baton, apr_pollfd_t *descriptor)
{
    pollcb_baton_t *pcb = (pollcb_baton_t *) baton;
    ABTS_PTR_EQUAL(pcb->tc, s[0], descriptor->desc.s);
    ABTS_PTR_EQUAL(pcb->tc, s[0], descriptor->client_data);
    pcb->count++;
    return APR_SUCCESS;
}

static void trigger_pollcb(abts_case *tc, void *data)
{
    apr_status_t rv;
    apr_pollfd_t socket_pollfd;
    pollcb_baton_t pcb;

    POLLCB_PREREQ;

    ABTS_PTR_NOTNULL(tc, s[0]);
    socket_pollfd.desc_type = APR_POLL_SOCKET;
    socket_pollfd.reqevents = APR_POLLIN;
    socket_pollfd.desc.s = s[0];
    socket_pollfd.client_data = s[0];
    rv = apr_pollcb_add(pollcb, &socket_pollfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

    send_msg(s, sa, 0, tc);
    pcb.tc = tc;
    pcb.count = 0;
    rv = apr_pollcb_poll(pollcb, -1, trigger_pollcb_cb, &pcb);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 1, pcb.count);

    rv = apr_pollcb_remove(pollcb, &socket_pollfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
}

static void timeout_pollcb(abts_case *tc, void *data)
{
    apr_status_t rv;
    pollcb_baton_t pcb;

    POLLCB_PREREQ;

    pcb.count = 0;
    pcb.tc = tc;

    rv = apr_pollcb_poll(pollcb, 1, trigger_pollcb_cb, &pcb);
    ABTS_INT_EQUAL(tc, 1, APR_STATUS_IS_TIMEUP(rv));
    ABTS_INT_EQUAL(tc, 0, pcb.count);
}

static void timeout_pollin_pollcb(abts_case *tc, void *data)
{
    apr_status_t rv;
    pollcb_baton_t pcb;
    apr_pollfd_t socket_pollfd;

    POLLCB_PREREQ;

    recv_msg(s, 0, p, tc);

    ABTS_PTR_NOTNULL(tc, s[0]);
    socket_pollfd.desc_type = APR_POLL_SOCKET;
    socket_pollfd.reqevents = APR_POLLIN;
    socket_pollfd.desc.s = s[0];
    socket_pollfd.client_data = s[0];
    rv = apr_pollcb_add(pollcb, &socket_pollfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

    pcb.count = 0;
    pcb.tc = tc;

    rv = apr_pollcb_poll(pollcb, 1, trigger_pollcb_cb, &pcb);
    ABTS_INT_EQUAL(tc, 1, APR_STATUS_IS_TIMEUP(rv));
    ABTS_INT_EQUAL(tc, 0, pcb.count);

    rv = apr_pollcb_remove(pollcb, &socket_pollfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
}

static void pollset_default(abts_case *tc, void *data)
{
    apr_status_t rv1, rv2;
    apr_pollset_t *pollset;

    /* verify that APR will successfully create a pollset if an invalid method
     * is specified as long as APR_POLLSET_NODEFAULT isn't specified
     * (no platform has both APR_POLLSET_PORT and APR_POLLSET_KQUEUE, so at
     * least one create call will succeed after having to switch to the default
     * type)
     */
    rv1 = apr_pollset_create_ex(&pollset, 1, p, 0, APR_POLLSET_PORT);

    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv1);
    ABTS_PTR_NOTNULL(tc, pollset);

    rv1 = apr_pollset_create_ex(&pollset, 1, p, 0, APR_POLLSET_KQUEUE);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv1);
    ABTS_PTR_NOTNULL(tc, pollset);

    /* verify that APR will fail to create a pollset if an invalid method is
     * specified along with APR_POLLSET_NODEFAULT
     * (no platform has both APR_POLLSET_PORT and APR_POLLSET_KQUEUE, so at
     * least one create call will fail since it can't switch to the default
     * type)
     */
    rv1 = apr_pollset_create_ex(&pollset, 1, p, APR_POLLSET_NODEFAULT,
                               APR_POLLSET_PORT);

    if (rv1 == APR_SUCCESS) {
        ABTS_PTR_NOTNULL(tc, pollset);
    }

    rv2 = apr_pollset_create_ex(&pollset, 1, p, APR_POLLSET_NODEFAULT,
                               APR_POLLSET_KQUEUE);
    if (rv2 == APR_SUCCESS) {
        ABTS_PTR_NOTNULL(tc, pollset);
    }

    ABTS_ASSERT(tc,
                "failure using APR_POLLSET_NODEFAULT with unsupported method",
                rv1 != APR_SUCCESS || rv2 != APR_SUCCESS);
}

static void pollcb_default(abts_case *tc, void *data)
{
    apr_status_t rv1, rv2;
    apr_pollcb_t *pollcb;

    /* verify that APR will successfully create a pollcb if an invalid method
     * is specified as long as APR_POLLSET_NODEFAULT isn't specified
     * (no platform has both APR_POLLSET_PORT and APR_POLLSET_KQUEUE, so at
     * least one create call will succeed after having to switch to the default
     * type)
     */
    rv1 = apr_pollcb_create_ex(&pollcb, 1, p, 0, APR_POLLSET_PORT);
    if (rv1 == APR_ENOTIMPL) {
        ABTS_NOT_IMPL(tc, "pollcb interface not supported");
        return;
    }

    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv1);
    ABTS_PTR_NOTNULL(tc, pollcb);

    rv1 = apr_pollcb_create_ex(&pollcb, 1, p, 0, APR_POLLSET_KQUEUE);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv1);
    ABTS_PTR_NOTNULL(tc, pollcb);

    /* verify that APR will fail to create a pollcb if an invalid method is
     * specified along with APR_POLLSET_NODEFAULT
     * (no platform has both APR_POLLSET_PORT and APR_POLLSET_KQUEUE, so at
     * least one create call will fail since it can't switch to the default
     * type)
     */
    rv1 = apr_pollcb_create_ex(&pollcb, 1, p, APR_POLLSET_NODEFAULT,
                               APR_POLLSET_PORT);

    if (rv1 == APR_SUCCESS) {
        ABTS_PTR_NOTNULL(tc, pollcb);
    }

    rv2 = apr_pollcb_create_ex(&pollcb, 1, p, APR_POLLSET_NODEFAULT,
                               APR_POLLSET_KQUEUE);
    if (rv2 == APR_SUCCESS) {
        ABTS_PTR_NOTNULL(tc, pollcb);
    }

    ABTS_ASSERT(tc,
                "failure using APR_POLLSET_NODEFAULT with unsupported method",
                rv1 != APR_SUCCESS || rv2 != APR_SUCCESS);


    /* verify basic behavior for another method fallback case (this caused
     * APR to crash before r834029)
     */

    rv1 = apr_pollcb_create_ex(&pollcb, 1, p, 0, APR_POLLSET_POLL);
    if (rv1 != APR_ENOTIMPL) {
        ABTS_INT_EQUAL(tc, rv1, APR_SUCCESS);
        ABTS_PTR_NOTNULL(tc, pollcb);
    }
}

static void pollset_wakeup(abts_case *tc, void *data)
{
    apr_status_t rv;
    apr_pollfd_t socket_pollfd;
    apr_pollset_t *pollset;
    apr_int32_t num;
    const apr_pollfd_t *descriptors;
    int i;

    rv = apr_pollset_create_ex(&pollset, 1, p, APR_POLLSET_WAKEABLE,
                               default_pollset_impl);
    if (rv == APR_ENOTIMPL) {
        ABTS_NOT_IMPL(tc, "apr_pollset_wakeup() not supported");
        return;
    }
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

    /* Send wakeup but no data; apr_pollset_poll() should return APR_EINTR.
     * Do it twice to test implementations that need to re-arm the events after
     * poll()ing (e.g. APR_POLLSET_PORT), hence verify that the wakeup pipe is
     * still in the place afterward.
     */
    for (i = 0; i < 2; ++i) {
        rv = apr_pollset_wakeup(pollset);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

        rv = apr_pollset_poll(pollset, -1, &num, &descriptors);
        ABTS_INT_EQUAL(tc, APR_EINTR, rv);
    }

    /* send wakeup and data; apr_pollset_poll() should return APR_SUCCESS */
    socket_pollfd.desc_type = APR_POLL_SOCKET;
    socket_pollfd.reqevents = APR_POLLIN;
    socket_pollfd.desc.s = s[0];
    socket_pollfd.client_data = s[0];
    rv = apr_pollset_add(pollset, &socket_pollfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

    send_msg(s, sa, 0, tc); apr_sleep(1000);

    rv = apr_pollset_wakeup(pollset);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

    rv = apr_pollset_poll(pollset, -1, &num, &descriptors);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 1, num);
}

/* Should never be invoked */
static apr_status_t wakeup_pollcb_cb(void *baton, apr_pollfd_t *descriptor)
{
    abts_case *tc = (abts_case *) baton;

    ABTS_FAIL(tc, "pollcb callback invoked on apr_pollcb_wakeup()");
    return APR_SUCCESS;
}

/* With the default method, or the method data */
static void pollcb_wakeup(abts_case *tc, void *data)
{
    apr_status_t rv;
    apr_pollcb_t *pcb;

    if (data) {
        rv = apr_pollcb_create_ex(&pcb, 1, p,
                                  APR_POLLSET_WAKEABLE | APR_POLLSET_NODEFAULT,
                                  *(const apr_pollset_method_e *)data);
    }
    else {
        rv = apr_pollcb_create_ex(&pcb, 1, p, APR_POLLSET_WAKEABLE,
                                  default_pollset_impl);
    }
    if (rv == APR_ENOTIMPL) {
        ABTS_NOT_IMPL(tc, "pollcb interface not supported");
        return;
    }
    else {
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    }

    rv = apr_pollcb_wakeup(pcb);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

    rv = apr_pollcb_poll(pcb, -1, wakeup_pollcb_cb, tc);
    ABTS_INT_EQUAL(tc, APR_EINTR, rv);
}

/* The pollset methods, those not available here are skipped */
static const apr_pollset_method_e pollset_methods[] = {
    APR_POLLSET_SELECT, APR_POLLSET_KQUEUE, APR_POLLSET_PORT,
    APR_POLLSET_EPOLL, APR_POLLSET_POLL, APR_POLLSET_AIO_MSGQ,
    APR_POLLSET_AFD
};
#define NUM_POLLSET_METHODS \
    (sizeof(pollset_methods) / sizeof(pollset_methods[0]))

/* The pollcb tests above, with every other method available.  They run
 * before pollset_wakeup() leaves a datagram to read on s[0].
 */
static void pollcb_methods(abts_case *tc, void *data)
{
    apr_pollcb_t *default_pollcb = pollcb;
    int i;

    for (i = 0; i < NUM_POLLSET_METHODS; i++) {
        apr_pollset_method_e m = pollset_methods[i];

        if ((default_pollcb && m == apr_pollcb_method_get(default_pollcb))
            || apr_pollcb_create_ex(&pollcb, LARGE_NUM_SOCKETS, p,
                                    APR_POLLSET_NODEFAULT, m) != APR_SUCCESS) {
            continue;
        }
        trigger_pollcb(tc, NULL);
        timeout_pollcb(tc, NULL);
        timeout_pollin_pollcb(tc, NULL);
        pollcb_wakeup(tc, (void *)&pollset_methods[i]);
    }
    pollcb = default_pollcb;
}

/* apr_pollset_add() (with ps) or apr_pollcb_add() of pfd requesting
 * APR_POLLIN and event: added where the options honor event, else refused
 * (APR_ENOTIMPL)
 */
static void check_option(abts_case *tc, apr_pollset_t *ps, apr_pollcb_t *pcb,
                         apr_pollfd_t *pfd, apr_int16_t options,
                         apr_int16_t event)
{
    apr_status_t rv;

    pfd->reqevents = APR_POLLIN | event;
    rv = ps ? apr_pollset_add(ps, pfd) : apr_pollcb_add(pcb, pfd);
    if (options & event) {
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
        if (ps) {
            apr_pollset_remove(ps, pfd);
        }
        else {
            apr_pollcb_remove(pcb, pfd);
        }
    }
    else {
        ABTS_INT_EQUAL(tc, APR_ENOTIMPL, rv);
    }
}

/* The method of each pollset and pollcb created, its name and options (the
 * same for pollsets and pollcbs), and apr_pollset_add()/apr_pollcb_add() of
 * a descriptor requesting an option refused (APR_ENOTIMPL) where not
 * honored.
 */
static void methods_options(abts_case *tc, void *data)
{
    apr_status_t rv;
    apr_socket_t *s;
    apr_pollfd_t pfd;
    apr_int16_t options;
    apr_poll_method_e m;
    int i, n = 0;

    m = apr_poll_method_default();
    ABTS_ASSERT(tc, "default resolved", m != APR_POLLSET_DEFAULT);
    ABTS_STR_EQUAL(tc, apr_poll_method_defname(), apr_poll_method_name(m));
    ABTS_STR_EQUAL(tc, apr_poll_method_name(m),
                   apr_poll_method_name(APR_POLLSET_DEFAULT));
    ABTS_INT_EQUAL(tc, apr_poll_method_options(m),
                   apr_poll_method_options(APR_POLLSET_DEFAULT));
    m = apr_poll_method_get();
    ABTS_ASSERT(tc, "apr_poll()'s method",
                m == APR_POLLSET_POLL || m == APR_POLLSET_SELECT);
    options = apr_poll_method_options(m);
    ABTS_ASSERT(tc, "apr_poll() polls IN and OUT",
                (options & (APR_POLLIN | APR_POLLOUT))
                == (APR_POLLIN | APR_POLLOUT));

    rv = apr_socket_create(&s, APR_INET, SOCK_STREAM, APR_PROTO_TCP, p);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    memset(&pfd, 0, sizeof(pfd));
    pfd.desc_type = APR_POLL_SOCKET;
    pfd.desc.s = s;

    for (i = 0; i < NUM_POLLSET_METHODS; i++) {
        apr_pollset_t *ps = NULL;
        apr_pollcb_t *pcb = NULL;

        m = pollset_methods[i];
        options = apr_poll_method_options(m);
        rv = apr_pollset_create_ex(&ps, 1, p, APR_POLLSET_NODEFAULT, m);
        if (rv != APR_SUCCESS) {
            continue;
        }
        n++;
        ABTS_INT_EQUAL(tc, m, apr_pollset_method_get(ps));
        ABTS_STR_EQUAL(tc, apr_pollset_method_name(ps),
                       apr_poll_method_name(m));
        ABTS_ASSERT(tc, "polls IN and OUT",
                    (options & (APR_POLLIN | APR_POLLOUT))
                    == (APR_POLLIN | APR_POLLOUT));
        check_option(tc, ps, NULL, &pfd, options, APR_POLLONESHOT);
        check_option(tc, ps, NULL, &pfd, options, APR_POLLET);
        check_option(tc, ps, NULL, &pfd, options, APR_POLLRDHUP);
        apr_pollset_destroy(ps);

        rv = apr_pollcb_create_ex(&pcb, 1, p, APR_POLLSET_NODEFAULT, m);
        if (rv != APR_SUCCESS) {
            continue;
        }
        ABTS_INT_EQUAL(tc, m, apr_pollcb_method_get(pcb));
        ABTS_STR_EQUAL(tc, apr_pollcb_method_name(pcb),
                       apr_poll_method_name(m));
        check_option(tc, NULL, pcb, &pfd, options, APR_POLLONESHOT);
        check_option(tc, NULL, pcb, &pfd, options, APR_POLLET);
        check_option(tc, NULL, pcb, &pfd, options, APR_POLLRDHUP);
    }
    ABTS_ASSERT(tc, "some method available", n > 0);
    apr_socket_close(s);
}

/* A connected pair of loopback TCP sockets, pollable on every platform
 * (files and pipes are not with !APR_FILES_AS_SOCKETS, e.g. Windows)
 */
static void make_socket_pair(abts_case *tc, apr_socket_t **rd,
                             apr_socket_t **wr)
{
    apr_sockaddr_t *sa;
    apr_socket_t *ls;
    apr_status_t rv;

    rv = apr_sockaddr_info_get(&sa, "127.0.0.1", APR_INET, 0, 0, p);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_socket_create(&ls, APR_INET, SOCK_STREAM, APR_PROTO_TCP, p);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_socket_bind(ls, sa);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_socket_listen(ls, 1);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_socket_addr_get(&sa, APR_LOCAL, ls);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

    rv = apr_socket_create(wr, APR_INET, SOCK_STREAM, APR_PROTO_TCP, p);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_socket_connect(*wr, sa);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_socket_accept(rd, ls, p);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    apr_socket_close(ls);
}

/* A readable descriptor: a socket, or a pipe (use_pipe) */
typedef struct {
    apr_socket_t *srd, *swr;
    apr_file_t *frd, *fwr;
} readable_t;

/* One more byte to read */
static void feed_readable(abts_case *tc, readable_t *r)
{
    apr_size_t len = 1;
    apr_status_t rv;

    if (r->fwr) {
        rv = apr_file_write(r->fwr, "x", &len);
    }
    else {
        rv = apr_socket_send(r->swr, "x", &len);
    }
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
}

static void make_readable(abts_case *tc, readable_t *r, apr_pollfd_t *pfd,
                          int use_pipe)
{
    apr_status_t rv;

    memset(r, 0, sizeof(*r));
    if (use_pipe) {
        rv = apr_file_pipe_create(&r->frd, &r->fwr, p);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
        pfd->desc_type = APR_POLL_FILE;
        pfd->desc.f = r->frd;
    }
    else {
        make_socket_pair(tc, &r->srd, &r->swr);
        pfd->desc_type = APR_POLL_SOCKET;
        pfd->desc.s = r->srd;
    }
    feed_readable(tc, r);
}

/* Read all there is to read (not readable anymore) */
static void drain_readable(readable_t *r)
{
    char buf[64];
    apr_size_t len;

    if (r->frd) {
        apr_file_pipe_timeout_set(r->frd, 0);
        do {
            len = sizeof(buf);
        } while (apr_file_read(r->frd, buf, &len) == APR_SUCCESS);
        apr_file_pipe_timeout_set(r->frd, -1);
    }
    else {
        apr_socket_timeout_set(r->srd, 0);
        do {
            len = sizeof(buf);
        } while (apr_socket_recv(r->srd, buf, &len) == APR_SUCCESS);
        apr_socket_timeout_set(r->srd, -1);
    }
}

static void close_readable(readable_t *r)
{
    if (r->frd) {
        apr_file_close(r->frd);
        apr_file_close(r->fwr);
    }
    else {
        apr_socket_close(r->srd);
        apr_socket_close(r->swr);
    }
}

#if APR_HAS_THREADS
/* Until the data sent arrived (apr_poll()) */
static void wait_readable(abts_case *tc, readable_t *r)
{
    apr_pollfd_t pfd;
    apr_int32_t nsds;
    apr_status_t rv;

    memset(&pfd, 0, sizeof(pfd));
    pfd.p = p;
    if (r->frd) {
        pfd.desc_type = APR_POLL_FILE;
        pfd.desc.f = r->frd;
    }
    else {
        pfd.desc_type = APR_POLL_SOCKET;
        pfd.desc.s = r->srd;
    }
    pfd.reqevents = APR_POLLIN;
    rv = apr_poll(&pfd, 1, &nsds, apr_time_from_sec(1));
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
}
#endif

/* The methods honoring APR_POLLONESHOT (the others refuse it) */
static int oneshot_supported(apr_poll_method_e m)
{
    return (apr_poll_method_options(m) & APR_POLLONESHOT) != 0;
}

static void oneshot_method(abts_case *tc, apr_pollset_method_e m,
                           int use_pipe, int *n)
{
    apr_status_t rv;
    apr_pollset_t *pollset;
    apr_pollfd_t pfd;
    readable_t r;
    apr_int32_t num;
    const apr_pollfd_t *descriptors;

    rv = apr_pollset_create_ex(&pollset, 1, p,
                               APR_POLLSET_NOCOPY | APR_POLLSET_NODEFAULT, m);
    if (rv != APR_SUCCESS
        || !oneshot_supported(apr_pollset_method_get(pollset))) {
        return;
    }
    ++*n;

    make_readable(tc, &r, &pfd, use_pipe);
    pfd.reqevents = APR_POLLIN | APR_POLLONESHOT;
    pfd.client_data = &r;
    rv = apr_pollset_add(pollset, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

    /* Returned once (as soon as the data arrived), then disarmed although
     * still readable
     */
    rv = apr_pollset_poll(pollset, apr_time_from_sec(1), &num, &descriptors);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 1, num);
    ABTS_PTR_EQUAL(tc, &r, descriptors[0].client_data);
    rv = apr_pollset_poll(pollset, 0, &num, &descriptors);
    ABTS_INT_EQUAL(tc, APR_TIMEUP, rv);

    /* Re-armed by an add */
    rv = apr_pollset_add(pollset, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_pollset_poll(pollset, 0, &num, &descriptors);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 1, num);

    /* Removed (disarmed already: found or not depending on the method),
     * then added again.
     */
    rv = apr_pollset_remove(pollset, &pfd);
    ABTS_ASSERT(tc, "remove", rv == APR_SUCCESS || APR_STATUS_IS_NOTFOUND(rv));
    rv = apr_pollset_poll(pollset, 0, &num, &descriptors);
    ABTS_INT_EQUAL(tc, APR_TIMEUP, rv);
    rv = apr_pollset_add(pollset, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_pollset_poll(pollset, 0, &num, &descriptors);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 1, num);

    close_readable(&r);
    apr_pollset_destroy(pollset);
}

static void pollset_oneshot(abts_case *tc, void *data)
{
    int i, n = 0;

    for (i = 0; i < NUM_POLLSET_METHODS; i++) {
        oneshot_method(tc, pollset_methods[i], 0, &n);
#if APR_FILES_AS_SOCKETS
        oneshot_method(tc, pollset_methods[i], 1, &n);
#endif
    }
    if (!n) {
        ABTS_NOT_IMPL(tc, "APR_POLLONESHOT not supported by any method's pollset here");
    }
}

/* APR_POLLET: a descriptor is returned once per new condition (here per
 * write to a drained descriptor: illumos' epoll, unlike Linux's, reports no
 * new edge for more data while still readable), not again while it stays
 * readable, without being added again; also when it was registered one-shot
 * before (adding it again edge-triggered replaces its events).
 */
static void edge_method(abts_case *tc, apr_pollset_method_e m, int use_pipe,
                        int *n)
{
    apr_status_t rv;
    apr_pollset_t *pollset;
    apr_pollfd_t pfd;
    readable_t r;
    apr_int32_t num;
    const apr_pollfd_t *descriptors;
    int i;

    rv = apr_pollset_create_ex(&pollset, 1, p,
                               APR_POLLSET_NOCOPY | APR_POLLSET_NODEFAULT, m);
    if (rv != APR_SUCCESS) {
        return;
    }
    make_readable(tc, &r, &pfd, use_pipe);
    pfd.client_data = &r;

    /* One-shot first, returned once (as soon as the data arrived) */
    pfd.reqevents = APR_POLLIN | APR_POLLONESHOT;
    rv = apr_pollset_add(pollset, &pfd);
    if (rv == APR_SUCCESS) {
        rv = apr_pollset_poll(pollset, apr_time_from_sec(1), &num,
                              &descriptors);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
        ABTS_INT_EQUAL(tc, 1, num);
    }

    /* Then edge-triggered (added again, or for the first time) */
    pfd.reqevents = APR_POLLIN | APR_POLLET;
    rv = apr_pollset_add(pollset, &pfd);
    if (rv == APR_ENOTIMPL) {
        close_readable(&r);
        apr_pollset_destroy(pollset);
        return;
    }
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ++*n;

    /* Drain what was returned, if anything, before counting the edges */
    (void)apr_pollset_poll(pollset, apr_time_from_msec(100), &num,
                           &descriptors);
    drain_readable(&r);

    for (i = 0; i < 3; i++) {
        /* One new condition per write, not again while still readable */
        feed_readable(tc, &r);
        rv = apr_pollset_poll(pollset, apr_time_from_msec(100), &num,
                              &descriptors);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
        ABTS_INT_EQUAL(tc, 1, num);
        ABTS_PTR_EQUAL(tc, &r, descriptors[0].client_data);
        rv = apr_pollset_poll(pollset, 0, &num, &descriptors);
        ABTS_INT_EQUAL(tc, APR_TIMEUP, rv);
        drain_readable(&r);
    }

    rv = apr_pollset_remove(pollset, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    close_readable(&r);
    apr_pollset_destroy(pollset);
}

/* A one-shot descriptor added again with other events (epoll, kqueue, afd)
 * no longer returns the events it stopped requesting.  kqueue has a filter
 * per event.
 */
static void oneshot_readd_method(abts_case *tc, apr_pollset_method_e m, int *n)
{
    apr_status_t rv;
    apr_pollset_t *pollset;
    apr_pollfd_t pfd;
    apr_socket_t *s;
    apr_sockaddr_t *sa;
    apr_int32_t num;
    apr_size_t len = 5;
    const apr_pollfd_t *descriptors;
    const char *name;

    rv = apr_pollset_create_ex(&pollset, 1, p,
                               APR_POLLSET_NOCOPY | APR_POLLSET_NODEFAULT, m);
    if (rv != APR_SUCCESS) {
        return;
    }
    name = apr_pollset_method_name(pollset);
    if (strcmp(name, "epoll") != 0 && strcmp(name, "kqueue") != 0
        && strcmp(name, "afd") != 0) {
        apr_pollset_destroy(pollset);
        return;
    }
    ++*n;

    make_socket(&s, &sa, 0, p, tc); /* any port, others' are in use */
    rv = apr_socket_addr_get(&sa, APR_LOCAL, s);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    pfd.desc_type = APR_POLL_SOCKET;
    pfd.desc.s = s;
    pfd.client_data = s;

    /* Waiting for input (nothing yet), then for output instead */
    pfd.reqevents = APR_POLLIN | APR_POLLONESHOT;
    rv = apr_pollset_add(pollset, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    pfd.reqevents = APR_POLLOUT | APR_POLLONESHOT;
    rv = apr_pollset_add(pollset, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_pollset_poll(pollset, 0, &num, &descriptors);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 1, num);
    ABTS_INT_EQUAL(tc, APR_POLLOUT, descriptors[0].rtnevents & APR_POLLOUT);

    /* Readable now, but not waited for anymore */
    rv = apr_socket_sendto(s, sa, 0, "hello", &len);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_pollset_poll(pollset, apr_time_from_msec(100), &num,
                          &descriptors);
    ABTS_INT_EQUAL(tc, APR_TIMEUP, rv);

    apr_socket_close(s);
    apr_pollset_destroy(pollset);
}

static void pollset_oneshot_readd(abts_case *tc, void *data)
{
    int i, n = 0;

    for (i = 0; i < NUM_POLLSET_METHODS; i++) {
        oneshot_readd_method(tc, pollset_methods[i], &n);
    }
    if (!n) {
        ABTS_NOT_IMPL(tc, "no epoll, kqueue nor afd");
    }
}

/* A descriptor removed while polled (not signalled yet) is not returned once
 * signalled, until added again.
 */
static void remove_polled_method(abts_case *tc, apr_pollset_method_e m,
                                 int *n)
{
    apr_status_t rv;
    apr_pollset_t *pollset;
    apr_pollfd_t pfd;
    apr_socket_t *rd, *wr;
    apr_int32_t num = 0;
    apr_size_t len = 1;
    const apr_pollfd_t *descriptors;

    rv = apr_pollset_create_ex(&pollset, 1, p, APR_POLLSET_NODEFAULT, m);
    if (rv != APR_SUCCESS) {
        return;
    }
    ++*n;

    make_socket_pair(tc, &rd, &wr);
    memset(&pfd, 0, sizeof(pfd));
    pfd.desc_type = APR_POLL_SOCKET;
    pfd.desc.s = rd;
    pfd.reqevents = APR_POLLIN;
    rv = apr_pollset_add(pollset, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_pollset_poll(pollset, 0, &num, &descriptors);
    ABTS_INT_EQUAL(tc, APR_TIMEUP, rv);

    /* Removed, then signalled: not returned */
    rv = apr_pollset_remove(pollset, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_socket_send(wr, "x", &len);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_pollset_poll(pollset, apr_time_from_msec(100), &num,
                          &descriptors);
    ABTS_ASSERT(tc, "not returned once removed",
                rv == APR_TIMEUP || (rv == APR_SUCCESS && num == 0));

    /* Added again: returned */
    rv = apr_pollset_add(pollset, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_pollset_poll(pollset, apr_time_from_sec(1), &num, &descriptors);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 1, num);

    apr_socket_close(rd);
    apr_socket_close(wr);
    apr_pollset_destroy(pollset);
}

static void pollset_remove_polled(abts_case *tc, void *data)
{
    int i, n = 0;

    for (i = 0; i < NUM_POLLSET_METHODS; i++) {
        remove_polled_method(tc, pollset_methods[i], &n);
    }
    if (!n) {
        ABTS_NOT_IMPL(tc, "no pollset method");
    }
}

#define REUSE_TRIES 16

/* A new socket with the descriptor value of a closed one, *sock set to it
 * or to NULL if none could be had.  The OS reuses a value just freed
 * (on Windows the last handle freed first, tried a few times), else dup2()
 * puts it there.
 */
static void reuse_socket(abts_case *tc, apr_os_sock_t value,
                         apr_socket_t **sock)
{
    apr_socket_t *tries[REUSE_TRIES];
    apr_os_sock_t os;
    apr_status_t rv;
    int i, n;

    *sock = NULL;
    for (n = 0; n < REUSE_TRIES && !*sock; n++) {
        rv = apr_socket_create(&tries[n], APR_INET, SOCK_STREAM,
                               APR_PROTO_TCP, p);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
        if (rv != APR_SUCCESS) {
            break;
        }
        apr_os_sock_get(&os, tries[n]);
        if (os == value) {
            *sock = tries[n];
        }
#ifndef WIN32
        else if (dup2(os, value) == value) {
            close(os);
            apr_os_sock_put(&tries[n], &value, p);
            *sock = tries[n];
        }
#endif
    }
    for (i = 0; i < n; i++) {
        if (tries[i] != *sock) {
            apr_socket_close(tries[i]);
        }
    }
}

/* A polled socket is closed without being removed, and a new socket with
 * its descriptor value put in its apr_socket_t (e.g. recycled) is added
 * before the next poll.  The new socket is returned once signalled, not
 * dropped with the closed one.  A polled socket added again and closed
 * without being removed is not returned anymore.  For the methods that
 * drop closed descriptors by themselves (epoll, kqueue, afd).
 */
static void reused_closed_method(abts_case *tc, apr_pollset_method_e m,
                                 int *n)
{
    apr_status_t rv;
    apr_pollset_t *pollset;
    apr_pollfd_t pfd;
    apr_socket_t *rd, *wr, *ls, *cl;
    apr_sockaddr_t *sa;
    apr_os_sock_t os;
    apr_int32_t num = 0;
    const apr_pollfd_t *descriptors;
    const char *name;

    rv = apr_pollset_create_ex(&pollset, 2, p, APR_POLLSET_NODEFAULT, m);
    if (rv != APR_SUCCESS) {
        return;
    }
    name = apr_pollset_method_name(pollset);
    if (strcmp(name, "epoll") != 0 && strcmp(name, "kqueue") != 0
        && strcmp(name, "afd") != 0) {
        apr_pollset_destroy(pollset);
        return;
    }

    make_socket_pair(tc, &rd, &wr);
    memset(&pfd, 0, sizeof(pfd));
    pfd.desc_type = APR_POLL_SOCKET;
    pfd.desc.s = rd;
    pfd.reqevents = APR_POLLIN;
    rv = apr_pollset_add(pollset, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_pollset_poll(pollset, 0, &num, &descriptors);
    ABTS_INT_EQUAL(tc, APR_TIMEUP, rv);

    /* Closed, its value reused by a listening socket, added again */
    apr_os_sock_get(&os, rd);
    apr_socket_close(rd);
    reuse_socket(tc, os, &ls);
    if (!ls) {
        apr_socket_close(wr);
        apr_pollset_destroy(pollset);
        return;
    }
    ++*n;
    rv = apr_sockaddr_info_get(&sa, "127.0.0.1", APR_INET, 0, 0, p);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_socket_bind(ls, sa);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_socket_listen(ls, 1);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_socket_addr_get(&sa, APR_LOCAL, ls);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    apr_os_sock_put(&rd, &os, p);
    rv = apr_pollset_add(pollset, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

    /* Signalled (a connection pending): returned */
    rv = apr_socket_create(&cl, APR_INET, SOCK_STREAM, APR_PROTO_TCP, p);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_socket_connect(cl, sa);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_pollset_poll(pollset, apr_time_from_sec(1), &num, &descriptors);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 1, num);
    if (rv == APR_SUCCESS && num == 1) {
        ABTS_PTR_EQUAL(tc, rd, descriptors[0].desc.s);
        ABTS_INT_EQUAL(tc, APR_POLLIN, descriptors[0].rtnevents & APR_POLLIN);
    }
    rv = apr_pollset_remove(pollset, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

    /* Not returned once polled, added again and closed without being
     * removed.  The client isn't readable, since nothing was sent to it and
     * its peer wasn't accepted.
     */
    pfd.desc.s = cl;
    rv = apr_pollset_add(pollset, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_pollset_poll(pollset, 0, &num, &descriptors);
    ABTS_INT_EQUAL(tc, APR_TIMEUP, rv);
    rv = apr_pollset_add(pollset, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    apr_socket_close(cl);
    rv = apr_pollset_poll(pollset, apr_time_from_msec(100), &num,
                          &descriptors);
    ABTS_ASSERT(tc, "not returned once closed",
                rv == APR_TIMEUP || (rv == APR_SUCCESS && num == 0));

    apr_pollset_destroy(pollset);
    apr_socket_close(wr);
    apr_socket_close(ls);
}

static void pollset_reused_closed(abts_case *tc, void *data)
{
    int i, n = 0;

    for (i = 0; i < NUM_POLLSET_METHODS; i++) {
        reused_closed_method(tc, pollset_methods[i], &n);
    }
    if (!n) {
        ABTS_NOT_IMPL(tc, "no epoll, kqueue nor afd, or no value reused");
    }
}

/* A listening socket with a connection pending (readable), at the address
 * of a client *cl connected to it
 */
static void listen_pending(abts_case *tc, apr_socket_t *ls, apr_socket_t **cl)
{
    apr_sockaddr_t *sa;
    apr_status_t rv;

    rv = apr_sockaddr_info_get(&sa, "127.0.0.1", APR_INET, 0, 0, p);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_socket_bind(ls, sa);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_socket_listen(ls, 1);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_socket_addr_get(&sa, APR_LOCAL, ls);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_socket_create(cl, APR_INET, SOCK_STREAM, APR_PROTO_TCP, p);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_socket_connect(*cl, sa);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
}

/* A level-triggered socket returned (not polled until the next poll) is
 * closed without being removed, and a new socket added in another
 * apr_socket_t reuses its value.  Only the new one is returned once
 * signalled.  For the methods that drop closed descriptors by
 * themselves (epoll, kqueue, afd).  With afd, a socket returned then closed
 * is removed (APR_SUCCESS), and not returned anymore even if a socket not
 * added reuses its value.
 */
static void closed_returned_method(abts_case *tc, apr_pollset_method_e m,
                                   int *n)
{
    apr_status_t rv;
    apr_pollset_t *pollset;
    apr_pollfd_t pfd, pfd2;
    apr_socket_t *rd, *wr, *ls, *cl;
    apr_os_sock_t os;
    apr_int32_t num = 0, i;
    apr_size_t len = 1;
    const apr_pollfd_t *descriptors;
    const char *name;
    int closed = 0, added = 0;

    rv = apr_pollset_create_ex(&pollset, 2, p, APR_POLLSET_NODEFAULT, m);
    if (rv != APR_SUCCESS) {
        return;
    }
    name = apr_pollset_method_name(pollset);
    if (strcmp(name, "epoll") != 0 && strcmp(name, "kqueue") != 0
        && strcmp(name, "afd") != 0) {
        apr_pollset_destroy(pollset);
        return;
    }

    /* Returned, closed, its value reused by a socket added */
    make_socket_pair(tc, &rd, &wr);
    memset(&pfd, 0, sizeof(pfd));
    pfd.desc_type = APR_POLL_SOCKET;
    pfd.desc.s = rd;
    pfd.reqevents = APR_POLLIN;
    rv = apr_pollset_add(pollset, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_socket_send(wr, "x", &len);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_pollset_poll(pollset, apr_time_from_sec(1), &num, &descriptors);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 1, num);
    apr_os_sock_get(&os, rd);
    apr_socket_close(rd);
    reuse_socket(tc, os, &ls);
    apr_socket_close(wr);
    if (!ls) {
        apr_pollset_destroy(pollset);
        return;
    }
    ++*n;
    listen_pending(tc, ls, &cl);
    pfd2 = pfd;
    pfd2.desc.s = ls;
    rv = apr_pollset_add(pollset, &pfd2);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_pollset_poll(pollset, apr_time_from_sec(1), &num, &descriptors);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    for (i = 0; rv == APR_SUCCESS && i < num; i++) {
        if (descriptors[i].desc.s == rd) {
            closed++;
        }
        else if (descriptors[i].desc.s == ls) {
            added++;
        }
    }
    ABTS_INT_EQUAL(tc, 0, closed);
    ABTS_INT_EQUAL(tc, 1, added);
    rv = apr_pollset_remove(pollset, &pfd2);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    apr_socket_close(cl);
    apr_socket_close(ls);

    if (strcmp(name, "afd") != 0) {
        apr_pollset_destroy(pollset);
        return;
    }

    /* Returned, closed then removed, its value reused by a socket not
     * added
     */
    make_socket_pair(tc, &rd, &wr);
    pfd.desc.s = rd;
    rv = apr_pollset_add(pollset, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_socket_send(wr, "x", &len);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_pollset_poll(pollset, apr_time_from_sec(1), &num, &descriptors);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 1, num);
    apr_os_sock_get(&os, rd);
    apr_socket_close(rd);
    rv = apr_pollset_remove(pollset, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    reuse_socket(tc, os, &ls);
    apr_socket_close(wr);
    cl = NULL;
    if (ls) {
        listen_pending(tc, ls, &cl);
    }
    rv = apr_pollset_poll(pollset, apr_time_from_msec(100), &num,
                          &descriptors);
    ABTS_ASSERT(tc, "not returned once removed",
                rv == APR_TIMEUP || (rv == APR_SUCCESS && num == 0));
    if (ls) {
        apr_socket_close(cl);
        apr_socket_close(ls);
    }
    apr_pollset_destroy(pollset);
}

static void pollset_closed_returned(abts_case *tc, void *data)
{
    int i, n = 0;

    for (i = 0; i < NUM_POLLSET_METHODS; i++) {
        closed_returned_method(tc, pollset_methods[i], &n);
    }
    if (!n) {
        ABTS_NOT_IMPL(tc, "no epoll, kqueue nor afd, or no value reused");
    }
}

/* A NOCOPY pollset returns the caller's descriptor as it is when returned,
 * its client_data changed since the add.  This is for the methods that keep
 * it (epoll, kqueue, afd).
 */
static void nocopy_method(abts_case *tc, apr_pollset_method_e m, int *n)
{
    static char old_data[] = "old", new_data[] = "new";
    apr_status_t rv;
    apr_pollset_t *pollset;
    apr_pollfd_t pfd;
    apr_socket_t *rd, *wr;
    apr_int32_t num = 0;
    apr_size_t len = 1;
    const apr_pollfd_t *descriptors;
    const char *name;

    rv = apr_pollset_create_ex(&pollset, 1, p,
                               APR_POLLSET_NOCOPY | APR_POLLSET_NODEFAULT, m);
    if (rv != APR_SUCCESS) {
        return;
    }
    name = apr_pollset_method_name(pollset);
    if (strcmp(name, "epoll") != 0 && strcmp(name, "kqueue") != 0
        && strcmp(name, "afd") != 0) {
        apr_pollset_destroy(pollset);
        return;
    }
    ++*n;

    make_socket_pair(tc, &rd, &wr);
    memset(&pfd, 0, sizeof(pfd));
    pfd.desc_type = APR_POLL_SOCKET;
    pfd.desc.s = rd;
    pfd.reqevents = APR_POLLIN;
    pfd.client_data = old_data;
    rv = apr_pollset_add(pollset, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    pfd.client_data = new_data;
    rv = apr_socket_send(wr, "x", &len);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_pollset_poll(pollset, apr_time_from_sec(1), &num, &descriptors);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 1, num);
    if (rv == APR_SUCCESS && num == 1) {
        ABTS_PTR_EQUAL(tc, new_data, descriptors[0].client_data);
        ABTS_INT_EQUAL(tc, APR_POLLIN, descriptors[0].rtnevents & APR_POLLIN);
    }

    rv = apr_pollset_remove(pollset, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    apr_pollset_destroy(pollset);
    apr_socket_close(rd);
    apr_socket_close(wr);
}

static void pollset_nocopy(abts_case *tc, void *data)
{
    int i, n = 0;

    for (i = 0; i < NUM_POLLSET_METHODS; i++) {
        nocopy_method(tc, pollset_methods[i], &n);
    }
    if (!n) {
        ABTS_NOT_IMPL(tc, "no epoll, kqueue nor afd");
    }
}

/* A socket polled for APR_POLLIN whose peer resets the connection (closed
 * with a zero linger timeout) is returned with APR_POLLIN, plus APR_POLLHUP
 * and APR_POLLERR for the methods that report them (Linux's epoll, afd).
 * illumos' epoll reports APR_POLLIN only.
 */
static void reset_method(abts_case *tc, apr_pollset_method_e m, int *n)
{
    apr_status_t rv;
    apr_pollset_t *pollset;
    apr_pollfd_t pfd;
    apr_socket_t *rd, *wr;
    apr_os_sock_t os;
    apr_int32_t num = 0;
    apr_int16_t expected = APR_POLLIN | APR_POLLHUP | APR_POLLERR;
    const apr_pollfd_t *descriptors;
    const char *name;
    struct linger li;

    rv = apr_pollset_create_ex(&pollset, 1, p, APR_POLLSET_NODEFAULT, m);
    if (rv != APR_SUCCESS) {
        return;
    }
    ++*n;
    name = apr_pollset_method_name(pollset);

    make_socket_pair(tc, &rd, &wr);
    memset(&pfd, 0, sizeof(pfd));
    pfd.desc_type = APR_POLL_SOCKET;
    pfd.desc.s = rd;
    pfd.reqevents = APR_POLLIN;
    rv = apr_pollset_add(pollset, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_pollset_poll(pollset, 0, &num, &descriptors);
    ABTS_INT_EQUAL(tc, APR_TIMEUP, rv);

    li.l_onoff = 1;
    li.l_linger = 0;
    apr_os_sock_get(&os, wr);
    ABTS_INT_EQUAL(tc, 0, setsockopt(os, SOL_SOCKET, SO_LINGER,
                                     (const char *)&li, sizeof(li)));
    apr_socket_close(wr);
    rv = apr_pollset_poll(pollset, apr_time_from_sec(1), &num, &descriptors);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 1, num);
    if (rv == APR_SUCCESS && num == 1) {
#ifdef __linux__
        if (strcmp(name, "epoll") == 0 || strcmp(name, "afd") == 0) {
#else
        if (strcmp(name, "afd") == 0) {
#endif
            ABTS_INT_EQUAL(tc, expected, descriptors[0].rtnevents & expected);
        }
        else {
            ABTS_ASSERT(tc, "reset returned", descriptors[0].rtnevents != 0);
        }
    }

    apr_pollset_destroy(pollset);
    apr_socket_close(rd);
}

static void pollset_reset(abts_case *tc, void *data)
{
    int i, n = 0;

    for (i = 0; i < NUM_POLLSET_METHODS; i++) {
        reset_method(tc, pollset_methods[i], &n);
    }
    if (!n) {
        ABTS_NOT_IMPL(tc, "no pollset method");
    }
}

/* An edge-triggered descriptor removed then added one-shot (APR_POLLET to
 * APR_POLLONESHOT requires a remove first): returned once, not again while
 * still readable until re-armed.
 */
static void edge_oneshot_method(abts_case *tc, apr_pollset_method_e m,
                                int use_pipe, int *n)
{
    apr_status_t rv;
    apr_pollset_t *pollset;
    apr_pollfd_t pfd;
    readable_t r;
    apr_int32_t num;
    const apr_pollfd_t *descriptors;
    apr_int16_t both = APR_POLLET | APR_POLLONESHOT;

    if ((apr_poll_method_options(m) & both) != both) {
        return;
    }
    rv = apr_pollset_create_ex(&pollset, 1, p,
                               APR_POLLSET_NOCOPY | APR_POLLSET_NODEFAULT, m);
    if (rv != APR_SUCCESS) {
        return;
    }
    ++*n;
    make_readable(tc, &r, &pfd, use_pipe);
    pfd.client_data = &r;

    pfd.reqevents = APR_POLLIN | APR_POLLET;
    rv = apr_pollset_add(pollset, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_pollset_poll(pollset, apr_time_from_sec(1), &num, &descriptors);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 1, num);
    rv = apr_pollset_remove(pollset, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

    /* One-shot now, the data still unread */
    pfd.reqevents = APR_POLLIN | APR_POLLONESHOT;
    rv = apr_pollset_add(pollset, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_pollset_poll(pollset, 0, &num, &descriptors);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 1, num);
    rv = apr_pollset_poll(pollset, 0, &num, &descriptors);
    ABTS_INT_EQUAL(tc, APR_TIMEUP, rv);

    /* Re-armed by an add */
    rv = apr_pollset_add(pollset, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_pollset_poll(pollset, 0, &num, &descriptors);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 1, num);

    close_readable(&r);
    apr_pollset_destroy(pollset);
}

static void pollset_edge_oneshot(abts_case *tc, void *data)
{
    int i, n = 0;

    for (i = 0; i < NUM_POLLSET_METHODS; i++) {
        edge_oneshot_method(tc, pollset_methods[i], 0, &n);
#if APR_FILES_AS_SOCKETS
        edge_oneshot_method(tc, pollset_methods[i], 1, &n);
#endif
    }
    /* Nothing reported when no method here supports both APR_POLLET and
     * APR_POLLONESHOT (each, never together): pollset_edge() or
     * pollset_oneshot() says so already
     */
}

static void pollset_edge(abts_case *tc, void *data)
{
    int i, n = 0;

    for (i = 0; i < NUM_POLLSET_METHODS; i++) {
        edge_method(tc, pollset_methods[i], 0, &n);
#if APR_FILES_AS_SOCKETS
        edge_method(tc, pollset_methods[i], 1, &n);
#endif
    }
    if (!n) {
        ABTS_NOT_IMPL(tc, "APR_POLLET not supported by any method's pollset here");
    }
}

/* APR_POLLEXCL descriptors, where the method honors it, in a pollset with
 * flags.  Level-triggered, edge-triggered and one-shot ones are added, the
 * last two added again (a re-arm) while still readable.  They are removed
 * (not returned anymore, even with more to read), added back, and returned
 * each time they are added.  APR_POLLEXCL is a hint, so it doesn't fail the
 * add where the method can't honor it with the other events (epoll with
 * APR_POLLONESHOT, APR_POLLPRI or APR_POLLRDHUP).
 */
static void exclusive_method(abts_case *tc, apr_pollset_method_e m,
                             apr_uint32_t flags, int *n)
{
    static const apr_int16_t reqevents[] = {
        APR_POLLIN | APR_POLLEXCL,
        APR_POLLIN | APR_POLLET | APR_POLLEXCL,
        APR_POLLIN | APR_POLLONESHOT | APR_POLLEXCL,
        APR_POLLIN | APR_POLLPRI | APR_POLLEXCL,
        APR_POLLIN | APR_POLLRDHUP | APR_POLLEXCL
    };
    apr_int16_t options = apr_poll_method_options(m);
    apr_status_t rv;
    apr_pollset_t *pollset;
    apr_pollfd_t pfd;
    readable_t r;
    apr_int32_t num;
    const apr_pollfd_t *descriptors;
    int i, j;

    if (!(options & APR_POLLEXCL)) {
        return;
    }
    rv = apr_pollset_create_ex(&pollset, 1, p,
                               flags | APR_POLLSET_NODEFAULT, m);
    if (rv != APR_SUCCESS) {
        return;
    }
    ++*n;

    for (i = 0; i < (int)(sizeof(reqevents) / sizeof(reqevents[0])); i++) {
        if ((reqevents[i] & options) != reqevents[i]) {
            continue; /* not all honored by the method */
        }
        make_readable(tc, &r, &pfd, 0);
        pfd.reqevents = reqevents[i];
        pfd.client_data = &r;

        /* Added, then added again if edge-triggered or one-shot.  A
         * level-triggered descriptor can't be added twice.
         */
        for (j = 0; j < 2; j++) {
            if (j && !(reqevents[i] & (APR_POLLET | APR_POLLONESHOT))) {
                break;
            }
            rv = apr_pollset_add(pollset, &pfd);
            ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
            rv = apr_pollset_poll(pollset, apr_time_from_sec(1), &num,
                                  &descriptors);
            ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
            ABTS_INT_EQUAL(tc, 1, num);
            if (num == 1) {
                ABTS_PTR_EQUAL(tc, &r, descriptors[0].client_data);
            }
        }

        rv = apr_pollset_remove(pollset, &pfd);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
        feed_readable(tc, &r);
        rv = apr_pollset_poll(pollset, apr_time_from_msec(100), &num,
                              &descriptors);
        ABTS_INT_EQUAL(tc, APR_TIMEUP, rv);

        /* Added back */
        rv = apr_pollset_add(pollset, &pfd);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
        rv = apr_pollset_poll(pollset, apr_time_from_sec(1), &num,
                              &descriptors);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
        ABTS_INT_EQUAL(tc, 1, num);

        rv = apr_pollset_remove(pollset, &pfd);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
        close_readable(&r);
    }
    apr_pollset_destroy(pollset);
}

/* A non-blocking connect() to tcp_to (a closed port): the socket, or NULL
 * if the connect() didn't go on in the background (refused at once)
 */
static apr_socket_t *refused_connect(abts_case *tc, apr_sockaddr_t *tcp_to)
{
    apr_socket_t *s;
    apr_status_t rv;

    rv = apr_socket_create(&s, APR_INET, SOCK_STREAM, APR_PROTO_TCP, p);
    APR_ASSERT_SUCCESS(tc, "create the connecting socket", rv);
    apr_socket_timeout_set(s, 0);
    rv = apr_socket_connect(s, tcp_to);
    if (!APR_STATUS_IS_EINPROGRESS(rv)) {
        apr_socket_close(s);
        return NULL;
    }
    return s;
}

#ifdef WIN32
/* The build number of Windows (RtlGetVersion() isn't capped by manifests
 * like GetVersionEx()), 0 if unavailable
 */
static DWORD windows_build(void)
{
    LONG (WINAPI *rtl_get_version)(OSVERSIONINFOW *);
    OSVERSIONINFOW info;
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");

    if (ntdll) {
        /* Through a generic function pointer type: no type punning, nor a
         * cast between function types that GCC warns about
         */
        rtl_get_version = (LONG (WINAPI *)(OSVERSIONINFOW *))
                          (void (*)(void))GetProcAddress(ntdll, "RtlGetVersion");
        if (rtl_get_version) {
            memset(&info, 0, sizeof(info));
            info.dwOSVersionInfoSize = sizeof(info);
            if (rtl_get_version(&info) == 0) {
                return info.dwBuildNumber;
            }
        }
    }
    return 0;
}
#endif

/* How a refused connect() is returned: APR_POLLOUT | APR_POLLERR (Linux also
 * APR_POLLHUP, Windows' select), or APR_POLLHUP alone (macOS)
 */
#define CONNECT_FAILED_EVENTS (APR_POLLOUT | APR_POLLERR | APR_POLLHUP)

/* A refused non-blocking connect() wakes up a poll for APR_POLLOUT, with
 * apr_poll() and every method (Windows' select() reports it in the except
 * set only, WSAPoll() not before Windows 10 2004).
 */
static void connect_failed(abts_case *tc, void *data)
{
    apr_socket_t *bound, *s;
    apr_sockaddr_t *sa, *to;
    apr_pollfd_t pfd;
    apr_int32_t num;
    apr_status_t rv;
    int i;

    rv = apr_sockaddr_info_get(&sa, "127.0.0.1", APR_INET, 0, 0, p);
    APR_ASSERT_SUCCESS(tc, "get the local address", rv);
    /* A free port, closed then: a connect() to a port bound but not
     * listening is refused by Linux, Windows and FreeBSD, but macOS drops
     * its SYN (the connect() goes on until it times out).
     */
    rv = apr_socket_create(&bound, APR_INET, SOCK_STREAM, APR_PROTO_TCP, p);
    APR_ASSERT_SUCCESS(tc, "create a socket for a free port", rv);
    rv = apr_socket_bind(bound, sa);
    APR_ASSERT_SUCCESS(tc, "bind it", rv);
    rv = apr_socket_addr_get(&to, APR_LOCAL, bound);
    APR_ASSERT_SUCCESS(tc, "get its address", rv);
    apr_socket_close(bound);

    memset(&pfd, 0, sizeof(pfd));
    pfd.desc_type = APR_POLL_SOCKET;
    pfd.reqevents = APR_POLLOUT;

    if ((s = refused_connect(tc, to)) != NULL) {
        pfd.desc.s = s;
        rv = apr_poll(&pfd, 1, &num, apr_time_from_sec(10));
        APR_ASSERT_SUCCESS(tc, "apr_poll() woken up by the refused connect", rv);
        ABTS_ASSERT(tc, apr_psprintf(p, "apr_poll(): APR_POLLOUT, APR_POLLERR or APR_POLLHUP (0x%x)",
                                     pfd.rtnevents),
                    pfd.rtnevents & CONNECT_FAILED_EVENTS);
        apr_socket_close(s);
    }

    for (i = 0; i < NUM_POLLSET_METHODS; i++) {
        apr_pollset_method_e m = pollset_methods[i];
        const apr_pollfd_t *descs = NULL;
        apr_pollset_t *pollset;
        const char *name = apr_poll_method_name(m);

#ifdef WIN32
        if (m == APR_POLLSET_POLL && windows_build() < 19041) {
            ABTS_NOT_IMPL(tc, "WSAPoll() doesn't report a failed connect() before Windows 10 2004");
            continue;
        }
#endif
        if (apr_pollset_create_ex(&pollset, 1, p, APR_POLLSET_NODEFAULT, m) != APR_SUCCESS) {
            continue;
        }
        if ((s = refused_connect(tc, to)) != NULL) {
            pfd.desc.s = s;
            rv = apr_pollset_add(pollset, &pfd);
            APR_ASSERT_SUCCESS(tc, apr_psprintf(p, "%s: add", name), rv);
            num = 0;
            rv = apr_pollset_poll(pollset, apr_time_from_sec(10), &num, &descs);
            APR_ASSERT_SUCCESS(tc, apr_psprintf(p, "%s: woken up by the refused connect", name), rv);
            ABTS_ASSERT(tc, apr_psprintf(p, "%s: APR_POLLOUT, APR_POLLERR or APR_POLLHUP (%d, 0x%x)",
                                         name, num, num == 1 ? descs[0].rtnevents : 0),
                        num == 1 && (descs[0].rtnevents & CONNECT_FAILED_EVENTS));
            apr_pollset_remove(pollset, &pfd);
            apr_socket_close(s);
        }
        apr_pollset_destroy(pollset);
    }
}

/* Poll pfd once with apr_poll() if pollset is NULL, else with the pollset,
 * and return the status.  The returned events go in *rtnevents, 0 if none.
 */
static apr_status_t poll_once(apr_pollset_t *pollset, apr_pollfd_t *pfd,
                              apr_interval_time_t timeout,
                              apr_int16_t *rtnevents)
{
    const apr_pollfd_t *descs = NULL;
    apr_int32_t num = 0;
    apr_status_t rv;

    *rtnevents = 0;
    if (!pollset) {
        rv = apr_poll(pfd, 1, &num, timeout);
        if (rv == APR_SUCCESS && num == 1) {
            *rtnevents = pfd->rtnevents;
        }
        return rv;
    }
    rv = apr_pollset_add(pollset, pfd);
    if (rv != APR_SUCCESS) {
        return rv;
    }
    rv = apr_pollset_poll(pollset, timeout, &num, &descs);
    if (rv == APR_SUCCESS && num == 1) {
        *rtnevents = descs[0].rtnevents;
    }
    apr_pollset_remove(pollset, pfd);
    return rv;
}

/* Write to s until it would block, since its peer doesn't read */
static void fill_send_buffer(abts_case *tc, apr_socket_t *s)
{
    char buf[8192];
    apr_size_t len, total = 0;
    apr_status_t rv;

    memset(buf, 'x', sizeof(buf));
    do {
        len = sizeof(buf);
        rv = apr_socket_send(s, buf, &len);
        total += len;
    } while (rv == APR_SUCCESS && total < 64 * 1024 * 1024);
    ABTS_ASSERT(tc, apr_psprintf(p, "fill the send buffer (%" APR_SIZE_T_FMT " bytes, %d)",
                                 total, rv),
                APR_STATUS_IS_EAGAIN(rv));
}

/* Out-of-band data waiting on a socket (TCP urgent data, not inline) must
 * not wake up a poll for APR_POLLIN, nor a poll for APR_POLLOUT while the
 * socket can't write.  Otherwise a caller that reads or writes finds nothing
 * to do and polls again at once.  This is checked with apr_poll() and every
 * method.  APR_POLLPRI must return the out-of-band data, with the methods
 * honoring it.
 */
static void urgent_data(abts_case *tc, void *data)
{
    apr_socket_t *rd, *wr;
    apr_os_sock_t fd;
    apr_pollfd_t pfd;
    apr_int16_t rtnevents;
    apr_status_t rv;
    apr_size_t len = 1;
    char c;
    int i;

    make_socket_pair(tc, &rd, &wr);
    apr_socket_opt_set(rd, APR_SO_SNDBUF, 4096);
    apr_socket_opt_set(wr, APR_SO_RCVBUF, 4096);
    /* macOS may lose urgent data that are the first on a connection */
    APR_ASSERT_SUCCESS(tc, "send", apr_socket_send(wr, "x", &len));
    APR_ASSERT_SUCCESS(tc, "receive", apr_socket_recv(rd, &c, &len));
    rv = apr_os_sock_get(&fd, wr);
    APR_ASSERT_SUCCESS(tc, "get the writer's fd", rv);
    ABTS_INT_EQUAL(tc, 1, (int)send(fd, "!", 1, MSG_OOB));

    apr_socket_timeout_set(rd, 0);
    apr_sleep(apr_time_from_msec(100)); /* let the urgent data arrive */

    memset(&pfd, 0, sizeof(pfd));
    pfd.desc_type = APR_POLL_SOCKET;
    pfd.desc.s = rd;

    for (i = -1; i < (int)NUM_POLLSET_METHODS; i++) {
        apr_pollset_method_e m = APR_POLLSET_DEFAULT;
        apr_pollset_t *pollset = NULL;
        const char *name = "apr_poll()";

        if (i >= 0) {
            m = pollset_methods[i];
            if (apr_pollset_create_ex(&pollset, 1, p, APR_POLLSET_NODEFAULT, m) != APR_SUCCESS) {
                continue;
            }
            name = apr_poll_method_name(m);
        }

        pfd.reqevents = APR_POLLIN;
        rv = poll_once(pollset, &pfd, apr_time_from_msec(100), &rtnevents);
        ABTS_ASSERT(tc, apr_psprintf(p, "%s: APR_POLLIN not woken up (%d, 0x%x)",
                                     name, rv, rtnevents),
                    APR_STATUS_IS_TIMEUP(rv));

        /* rd can't write now.  The kernel may still make room meanwhile
         * (FreeBSD sizes its buffers automatically), and then only
         * APR_POLLOUT may be returned.
         */
        fill_send_buffer(tc, rd);
        pfd.reqevents = APR_POLLOUT;
        rv = poll_once(pollset, &pfd, apr_time_from_msec(100), &rtnevents);
        ABTS_ASSERT(tc, apr_psprintf(p, "%s: APR_POLLOUT not woken up by the urgent data (%d, 0x%x)",
                                     name, rv, rtnevents),
                    APR_STATUS_IS_TIMEUP(rv)
                    || (rv == APR_SUCCESS && rtnevents == APR_POLLOUT));

        /* Every method honoring APR_POLLPRI must return the out-of-band data
         * for it, and apr_poll() does too, but with macOS' poll().
         */
#ifdef __APPLE__
        if (!pollset) {
            ABTS_NOT_IMPL(tc, "apr_poll(): macOS' poll() doesn't report "
                              "out-of-band data");
        }
        else
#endif
        if (!pollset || (apr_poll_method_options(m) & APR_POLLPRI)) {
            pfd.reqevents = APR_POLLIN | APR_POLLPRI;
            rv = poll_once(pollset, &pfd, apr_time_from_msec(100), &rtnevents);
            ABTS_ASSERT(tc, apr_psprintf(p, "%s: APR_POLLPRI only (%d, 0x%x)",
                                         name, rv, rtnevents),
                        rv == APR_SUCCESS && rtnevents == APR_POLLPRI);
        }

        if (pollset) {
            apr_pollset_destroy(pollset);
        }
    }

    apr_socket_close(rd);
    apr_socket_close(wr);
}

/* apr_poll() on a socket asking only for an event that is only returned
 * (APR_POLLHUP) waits for its timeout, also with select() on Windows, which
 * refuses to wait with no socket in any set.
 */
static void apr_poll_returned_only(abts_case *tc, void *data)
{
    apr_socket_t *rd, *wr;
    apr_pollfd_t pfd;
    apr_int32_t num = 0;
    apr_status_t rv;

    make_socket_pair(tc, &rd, &wr);
    memset(&pfd, 0, sizeof(pfd));
    pfd.desc_type = APR_POLL_SOCKET;
    pfd.desc.s = rd;
    pfd.reqevents = APR_POLLHUP;
    rv = apr_poll(&pfd, 1, &num, apr_time_from_msec(100));
    ABTS_ASSERT(tc, apr_psprintf(p, "apr_poll() for APR_POLLHUP only timed out (%d, %d)", rv, num),
                APR_STATUS_IS_TIMEUP(rv));

    apr_socket_close(rd);
    apr_socket_close(wr);
}

#ifdef WIN32
/* apr_poll() refuses more than FD_SETSIZE sockets */
static void apr_poll_too_many(abts_case *tc, void *data)
{
    apr_pool_t *sp;
    apr_pollfd_t *pfds;
    apr_int32_t num;
    apr_status_t rv;
    int i;

    apr_pool_create(&sp, p);
    pfds = apr_pcalloc(sp, (FD_SETSIZE + 1) * sizeof(*pfds));
    for (i = 0; i <= FD_SETSIZE; i++) {
        rv = apr_socket_create(&pfds[i].desc.s, APR_INET, SOCK_DGRAM, 0, sp);
        APR_ASSERT_SUCCESS(tc, "create a socket", rv);
        pfds[i].desc_type = APR_POLL_SOCKET;
        pfds[i].reqevents = APR_POLLIN;
    }

    num = -1;
    rv = apr_poll(pfds, FD_SETSIZE + 1, &num, 0);
    ABTS_INT_EQUAL(tc, APR_EINVAL, rv);
    ABTS_INT_EQUAL(tc, 0, num);

    rv = apr_poll(pfds, FD_SETSIZE, &num, 0);
    ABTS_INT_EQUAL(tc, APR_TIMEUP, rv);

    apr_pool_destroy(sp);
}
#endif

static void pollset_exclusive(abts_case *tc, void *data)
{
    int i, n = 0;

    for (i = 0; i < NUM_POLLSET_METHODS; i++) {
        exclusive_method(tc, pollset_methods[i], 0, &n);
        exclusive_method(tc, pollset_methods[i], APR_POLLSET_NOCOPY, &n);
    }
    if (!n) {
        ABTS_NOT_IMPL(tc, "APR_POLLEXCL not supported by any method's pollset here");
    }
}

/* Counts the descriptors returned by apr_pollcb_poll() */
static apr_status_t oneshot_pollcb_cb(void *baton, apr_pollfd_t *descriptor)
{
    (*(int *)baton)++;
    return APR_SUCCESS;
}

static void oneshot_pollcb_method(abts_case *tc, apr_pollset_method_e m,
                                  int use_pipe, int *n)
{
    apr_status_t rv;
    apr_pollcb_t *pcb;
    apr_pollfd_t pfd;
    readable_t r;
    int got;

    rv = apr_pollcb_create_ex(&pcb, 1, p, APR_POLLSET_NODEFAULT, m);
    if (rv != APR_SUCCESS) {
        return;
    }
    ++*n;

    make_readable(tc, &r, &pfd, use_pipe);
    pfd.reqevents = APR_POLLIN | APR_POLLONESHOT;
    pfd.client_data = &r;
    rv = apr_pollcb_add(pcb, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

    /* Returned once (as soon as the data arrived), then disarmed although
     * still readable
     */
    got = 0;
    rv = apr_pollcb_poll(pcb, apr_time_from_sec(1), oneshot_pollcb_cb, &got);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 1, got);
    got = 0;
    rv = apr_pollcb_poll(pcb, 0, oneshot_pollcb_cb, &got);
    ABTS_INT_EQUAL(tc, APR_TIMEUP, rv);
    ABTS_INT_EQUAL(tc, 0, got);

    /* Re-armed by an add */
    rv = apr_pollcb_add(pcb, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    got = 0;
    rv = apr_pollcb_poll(pcb, 0, oneshot_pollcb_cb, &got);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 1, got);

    /* Removed (disarmed already: found or not depending on the method),
     * then added again.
     */
    rv = apr_pollcb_remove(pcb, &pfd);
    ABTS_ASSERT(tc, "remove", rv == APR_SUCCESS || APR_STATUS_IS_NOTFOUND(rv));
    got = 0;
    rv = apr_pollcb_poll(pcb, 0, oneshot_pollcb_cb, &got);
    ABTS_INT_EQUAL(tc, APR_TIMEUP, rv);
    ABTS_INT_EQUAL(tc, 0, got);
    rv = apr_pollcb_add(pcb, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    got = 0;
    rv = apr_pollcb_poll(pcb, 0, oneshot_pollcb_cb, &got);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 1, got);

    close_readable(&r);
}

static void pollcb_oneshot(abts_case *tc, void *data)
{
    int i, n = 0;

    for (i = 0; i < NUM_POLLSET_METHODS; i++) {
        oneshot_pollcb_method(tc, pollset_methods[i], 0, &n);
#if APR_FILES_AS_SOCKETS
        oneshot_pollcb_method(tc, pollset_methods[i], 1, &n);
#endif
    }
    if (!n) {
        ABTS_NOT_IMPL(tc, "pollcb interface not supported");
    }
}

#if APR_HAS_THREADS
struct threadsafe_poller {
    apr_pollset_t *pollset;
    int got;
};

static void * APR_THREAD_FUNC threadsafe_poll(apr_thread_t *thd, void *data)
{
    struct threadsafe_poller *poller = data;
    apr_interval_time_t deadline = apr_time_monotonic() + apr_time_from_sec(5);
    const apr_pollfd_t *descriptors;
    apr_int32_t num, i;
    apr_status_t rv;

    /* Until the descriptor added meanwhile is returned (APR_EINTR when the
     * poll is interrupted for it to be polled), or the deadline.
     */
    while (!poller->got && apr_time_monotonic() < deadline) {
        rv = apr_pollset_poll(poller->pollset, apr_time_from_msec(100),
                              &num, &descriptors);
        for (i = 0; rv == APR_SUCCESS && i < num; i++) {
            if (descriptors[i].client_data == poller) {
                poller->got = 1;
            }
        }
    }
    apr_thread_exit(thd, APR_SUCCESS);
    return NULL;
}

/* A readable descriptor added to a THREADSAFE pollset of method m while
 * another thread polls it is returned to that thread: a socket, or a pipe
 * (use_pipe, where files are pollable).
 */
static void threadsafe_method(abts_case *tc, apr_pollset_method_e m,
                              int use_pipe, int *n)
{
    apr_status_t rv, retval;
    struct threadsafe_poller poller;
    apr_thread_t *thd;
    apr_pollfd_t pfd;
    readable_t r;

    rv = apr_pollset_create_ex(&poller.pollset, 2, p,
                               APR_POLLSET_THREADSAFE | APR_POLLSET_WAKEABLE |
                               APR_POLLSET_NODEFAULT, m);
    if (rv != APR_SUCCESS) {
        return;
    }
    ++*n;
    poller.got = 0;

    make_readable(tc, &r, &pfd, use_pipe);
    pfd.reqevents = APR_POLLIN;
    pfd.client_data = &poller;

    rv = apr_thread_create(&thd, NULL, threadsafe_poll, &poller, p);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    apr_sleep(apr_time_from_msec(20)); /* let it poll */

    /* Added while the other thread polls */
    rv = apr_pollset_add(poller.pollset, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

    apr_thread_join(&retval, thd);
    ABTS_INT_EQUAL(tc, 1, poller.got);

    close_readable(&r);
    apr_pollset_destroy(poller.pollset);
}

static void pollset_threadsafe(abts_case *tc, void *data)
{
    int i, n = 0;

    for (i = 0; i < NUM_POLLSET_METHODS; i++) {
        threadsafe_method(tc, pollset_methods[i], 0, &n);
#if APR_FILES_AS_SOCKETS
        threadsafe_method(tc, pollset_methods[i], 1, &n);
#endif
    }
    if (!n) {
        ABTS_NOT_IMPL(tc, "APR_POLLSET_THREADSAFE not supported by any method's pollset here");
    }
}

struct remove_close_poller {
    apr_pollset_t *pollset;
    apr_pollset_poller_t *poller; /* else apr_pollset_poll() */
    volatile int stop;
    apr_status_t failed;
};

static void * APR_THREAD_FUNC remove_close_poll(apr_thread_t *thd, void *data)
{
    struct remove_close_poller *poller = data;
    const apr_pollfd_t *descriptors;
    apr_int32_t num;
    apr_status_t rv;

    while (!poller->stop) {
        if (poller->poller) {
            rv = apr_pollset_poller_poll(poller->poller,
                                         apr_time_from_msec(10), &num,
                                         &descriptors);
        }
        else {
            rv = apr_pollset_poll(poller->pollset, apr_time_from_msec(10),
                                  &num, &descriptors);
        }
        if (rv != APR_SUCCESS && rv != APR_EINTR && !APR_STATUS_IS_TIMEUP(rv)
            && poller->failed == APR_SUCCESS) {
            poller->failed = rv;
        }
    }
    apr_thread_exit(thd, APR_SUCCESS);
    return NULL;
}

/* Sockets added to a THREADSAFE pollset of method m, then removed and closed
 * while other threads poll it (with apr_pollset_poll(), and a poller where
 * supported): the polls don't fail (APR_EINTR at worst).
 */
static void remove_close_method(abts_case *tc, apr_pollset_method_e m, int *n)
{
    struct remove_close_poller pollers[2];
    apr_thread_t *thds[2];
    apr_status_t rv, retval;
    apr_pollset_t *pollset;
    apr_pollfd_t pfd;
    int i, nthds = 0;

    rv = apr_pollset_create_ex(&pollset, 4, p,
                               APR_POLLSET_THREADSAFE | APR_POLLSET_NOCOPY |
                               APR_POLLSET_NODEFAULT, m);
    if (rv != APR_SUCCESS) {
        return;
    }
    ++*n;

    memset(pollers, 0, sizeof(pollers));
    for (i = 0; i < 2; i++) {
        pollers[i].pollset = pollset;
        if (i == 1) {
            rv = apr_pollset_poller_create(&pollers[i].poller, pollset, 4, p);
            if (rv != APR_SUCCESS) {
                break;
            }
        }
        rv = apr_thread_create(&thds[i], NULL, remove_close_poll, &pollers[i],
                               p);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
        nthds++;
    }

    memset(&pfd, 0, sizeof(pfd));
    pfd.desc_type = APR_POLL_SOCKET;
    pfd.reqevents = APR_POLLIN;
    for (i = 0; i < 200; i++) {
        apr_socket_t *rd, *wr;

        make_socket_pair(tc, &rd, &wr);
        pfd.desc.s = rd;
        rv = apr_pollset_add(pollset, &pfd);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
        apr_sleep(apr_time_from_msec(1)); /* let them poll it */
        rv = apr_pollset_remove(pollset, &pfd);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
        apr_socket_close(rd);
        apr_socket_close(wr);
    }

    for (i = 0; i < nthds; i++) {
        pollers[i].stop = 1;
        apr_thread_join(&retval, thds[i]);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, pollers[i].failed);
    }
    apr_pollset_destroy(pollset);
}

static void pollset_threadsafe_remove_close(abts_case *tc, void *data)
{
    int i, n = 0;

    for (i = 0; i < NUM_POLLSET_METHODS; i++) {
        remove_close_method(tc, pollset_methods[i], &n);
    }
    if (!n) {
        ABTS_NOT_IMPL(tc, "APR_POLLSET_THREADSAFE not supported by any method's pollset here");
    }
}
#endif

/* The methods whose pollcb meets the contract documented in apr_poll.h.
 * The tests below run for each one built here.
 */
static const apr_pollset_method_e pollcb_contract_methods[] = {
    APR_POLLSET_EPOLL, APR_POLLSET_KQUEUE, APR_POLLSET_PORT, APR_POLLSET_POLL,
    APR_POLLSET_SELECT, APR_POLLSET_AFD
};
#define NUM_POLLCB_CONTRACT_METHODS \
    (sizeof(pollcb_contract_methods) / sizeof(pollcb_contract_methods[0]))

/* A pollcb of the method data (with flags), or 0 if not available here */
static int contract_pollcb_create(abts_case *tc, apr_pollcb_t **pcb,
                                  apr_uint32_t size, apr_uint32_t flags,
                                  void *data)
{
    apr_pollset_method_e m = *(const apr_pollset_method_e *)data;

    if (apr_pollcb_create_ex(pcb, size, p, flags | APR_POLLSET_NODEFAULT,
                             m) != APR_SUCCESS) {
        ABTS_NOT_IMPL(tc, apr_psprintf(p, "%s pollcb not supported",
                                       apr_poll_method_name(m)));
        return 0;
    }
    return 1;
}

/* Wait for the n (at most 3) descriptors to be all readable (at most 5 s),
 * so that the next poll reports them together.  With kqueue, only if they
 * are added once readable: the add of a ready descriptor queues its event.
 */
static void wait_all_readable(abts_case *tc, const apr_pollfd_t *pfds, int n)
{
    apr_interval_time_t deadline = apr_time_monotonic() + apr_time_from_sec(5);
    apr_pollfd_t fds[3];
    apr_int32_t nsds = 0;
    int i;

    do {
        for (i = 0; i < n; i++) {
            fds[i] = pfds[i];
            fds[i].reqevents = APR_POLLIN;
            fds[i].rtnevents = 0;
        }
        if (apr_poll(fds, n, &nsds, apr_time_from_msec(10)) != APR_SUCCESS) {
            nsds = 0;
        }
    } while (nsds < n && apr_time_monotonic() < deadline);
    ABTS_INT_EQUAL(tc, n, nsds);
    /* kqueue may queue an event a moment after poll() saw it ready */
    apr_sleep(apr_time_from_msec(10));
}

/* Removes the descriptor called back */
static apr_status_t remove_self_pollcb_cb(void *baton, apr_pollfd_t *descriptor)
{
    apr_pollcb_t *pcb = descriptor->client_data;

    (*(int *)baton)++;
    return apr_pollcb_remove(pcb, descriptor);
}

/* The callbacks remove their own descriptor, without waiting for
 * themselves.  Both ready ones are called back once, then not polled.
 */
static void pollcb_remove_in_cb(abts_case *tc, void *data)
{
    apr_pollcb_t *pcb;
    apr_pollfd_t pfds[2];
    readable_t r[2];
    apr_status_t rv;
    int i, got = 0;

    if (!contract_pollcb_create(tc, &pcb, 2, 0, data)) {
        return;
    }
    for (i = 0; i < 2; i++) {
        make_readable(tc, &r[i], &pfds[i], 0);
        pfds[i].reqevents = APR_POLLIN;
        pfds[i].client_data = pcb;
        rv = apr_pollcb_add(pcb, &pfds[i]);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    }
    wait_all_readable(tc, pfds, 2);

    /* Both called back, by one call or two */
    for (i = 0; i < 2 && got < 2; i++) {
        rv = apr_pollcb_poll(pcb, apr_time_from_sec(1), remove_self_pollcb_cb,
                             &got);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    }
    ABTS_INT_EQUAL(tc, 2, got);
    rv = apr_pollcb_poll(pcb, apr_time_from_msec(10), remove_self_pollcb_cb,
                         &got);
    ABTS_INT_EQUAL(tc, 1, APR_STATUS_IS_TIMEUP(rv));
    ABTS_INT_EQUAL(tc, 2, got);

    for (i = 0; i < 2; i++) {
        close_readable(&r[i]);
    }
}

/* The callback removes the other ready descriptor and adds a third one.
 * The removed one is not called back by the running call, and the added
 * one is by the next.
 */
struct cb_add_remove {
    apr_pollcb_t *pollcb;
    apr_pollfd_t pfds[3];
    int called[3];
};

static apr_status_t add_remove_pollcb_cb(void *baton, apr_pollfd_t *descriptor)
{
    struct cb_add_remove *st = baton;
    int i = (int)(descriptor - st->pfds);

    st->called[i]++;
    if (i < 2 && st->called[0] + st->called[1] == 1) {
        apr_status_t rv;

        rv = apr_pollcb_remove(st->pollcb, &st->pfds[1 - i]);
        if (rv == APR_SUCCESS) {
            rv = apr_pollcb_add(st->pollcb, &st->pfds[2]);
        }
        return rv;
    }
    return APR_SUCCESS;
}

static void pollcb_add_remove_in_cb(abts_case *tc, void *data)
{
    struct cb_add_remove st;
    readable_t r[3];
    apr_status_t rv;
    int i;

    memset(&st, 0, sizeof(st));
    if (!contract_pollcb_create(tc, &st.pollcb, 3, 0, data)) {
        return;
    }
    for (i = 0; i < 3; i++) {
        make_readable(tc, &r[i], &st.pfds[i], 0);
        st.pfds[i].reqevents = APR_POLLIN;
    }
    /* The first two reported by the same call, the third one ready when
     * added by the callback
     */
    wait_all_readable(tc, st.pfds, 3);
    for (i = 0; i < 2; i++) {
        rv = apr_pollcb_add(st.pollcb, &st.pfds[i]);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    }

    rv = apr_pollcb_poll(st.pollcb, apr_time_from_sec(1),
                         add_remove_pollcb_cb, &st);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 1, st.called[0] + st.called[1]);
    ABTS_INT_EQUAL(tc, 0, st.called[2]);

    rv = apr_pollcb_poll(st.pollcb, apr_time_from_sec(1),
                         add_remove_pollcb_cb, &st);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 2, st.called[0] + st.called[1]);
    ABTS_INT_EQUAL(tc, 1, st.called[2]);

    for (i = 0; i < 3; i++) {
        close_readable(&r[i]);
    }
}

/* The callback for one of two ready descriptors removes the other one and
 * reuses its apr_pollfd_t for an idle socket, which it adds.  The running
 * call doesn't call that one back, its socket not ready.
 */
struct cb_slot_reuse {
    apr_pollcb_t *pollcb;
    apr_pollfd_t pfds[2];
    apr_socket_t *idle;
    int calls, reused_calls;
};

static apr_status_t slot_reuse_pollcb_cb(void *baton,
                                         apr_pollfd_t *descriptor)
{
    struct cb_slot_reuse *st = baton;
    apr_pollfd_t *other;
    apr_status_t rv;

    if (descriptor->client_data == st) {
        st->reused_calls++;
        return APR_SUCCESS;
    }
    if (st->calls++) {
        return APR_SUCCESS;
    }
    other = &st->pfds[1 - (descriptor - st->pfds)];
    rv = apr_pollcb_remove(st->pollcb, other);
    if (rv == APR_SUCCESS) {
        other->desc.s = st->idle;
        other->rtnevents = 0;
        other->client_data = st;
        rv = apr_pollcb_add(st->pollcb, other);
    }
    return rv;
}

static void pollcb_slot_reuse_in_cb(abts_case *tc, void *data)
{
    struct cb_slot_reuse st;
    apr_socket_t *idle_wr;
    readable_t r[2];
    apr_status_t rv;
    int i;

    memset(&st, 0, sizeof(st));
    if (!contract_pollcb_create(tc, &st.pollcb, 2, 0, data)) {
        return;
    }
    make_socket_pair(tc, &st.idle, &idle_wr);
    for (i = 0; i < 2; i++) {
        make_readable(tc, &r[i], &st.pfds[i], 0);
        st.pfds[i].reqevents = APR_POLLIN;
    }
    wait_all_readable(tc, st.pfds, 2); /* reported by the same call */
    for (i = 0; i < 2; i++) {
        rv = apr_pollcb_add(st.pollcb, &st.pfds[i]);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    }

    rv = apr_pollcb_poll(st.pollcb, apr_time_from_sec(1),
                         slot_reuse_pollcb_cb, &st);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 1, st.calls);
    ABTS_INT_EQUAL(tc, 0, st.reused_calls);

    for (i = 0; i < 2; i++) {
        close_readable(&r[i]);
    }
    apr_socket_close(st.idle);
    apr_socket_close(idle_wr);
}

/* The callback for one of two ready APR_POLLONESHOT descriptors re-arms the
 * other one's socket with another apr_pollfd_t.  The old apr_pollfd_t is
 * not called back by the running call, and the new one is by the next call.
 */
struct cb_rearm_other {
    apr_pollcb_t *pollcb;
    apr_pollfd_t pfds[2];
    apr_pollfd_t rearmed;
    int calls[2], rearmed_calls;
};

static apr_status_t rearm_other_pollcb_cb(void *baton,
                                          apr_pollfd_t *descriptor)
{
    struct cb_rearm_other *st = baton;
    int i;

    if (descriptor == &st->rearmed) {
        st->rearmed_calls++;
        return APR_SUCCESS;
    }
    i = (int)(descriptor - st->pfds);
    if (st->calls[i]++ || st->calls[1 - i]) {
        return APR_SUCCESS;
    }
    st->rearmed = st->pfds[1 - i];
    st->rearmed.rtnevents = 0;
    return apr_pollcb_add(st->pollcb, &st->rearmed);
}

static void pollcb_rearm_other_in_cb(abts_case *tc, void *data)
{
    struct cb_rearm_other st;
    readable_t r[2];
    apr_status_t rv;
    int i;

    memset(&st, 0, sizeof(st));
    if (!contract_pollcb_create(tc, &st.pollcb, 2, 0, data)) {
        return;
    }
    for (i = 0; i < 2; i++) {
        make_readable(tc, &r[i], &st.pfds[i], 0);
        st.pfds[i].reqevents = APR_POLLIN | APR_POLLONESHOT;
    }
    wait_all_readable(tc, st.pfds, 2); /* reported by the same call */
    for (i = 0; i < 2; i++) {
        rv = apr_pollcb_add(st.pollcb, &st.pfds[i]);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    }

    rv = apr_pollcb_poll(st.pollcb, apr_time_from_sec(1),
                         rearm_other_pollcb_cb, &st);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 1, st.calls[0] + st.calls[1]);
    ABTS_INT_EQUAL(tc, 0, st.rearmed_calls);

    rv = apr_pollcb_poll(st.pollcb, apr_time_from_sec(1),
                         rearm_other_pollcb_cb, &st);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 1, st.calls[0] + st.calls[1]);
    ABTS_INT_EQUAL(tc, 1, st.rearmed_calls);

    for (i = 0; i < 2; i++) {
        close_readable(&r[i]);
    }
}

/* Two ready APR_POLLONESHOT descriptors, each in its own allocated
 * apr_pollfd_t.  The callback for one removes the other, scrubs and frees
 * its apr_pollfd_t, and adds its socket again with a new apr_pollfd_t.  The
 * freed one is neither called back nor read, as a sanitizer would tell.  The
 * new one is not called back with the old report by the running call, but
 * by the next one.
 */
struct cb_free_other {
    apr_pollcb_t *pollcb;
    apr_pollfd_t *pfds[2];
    apr_pollfd_t *readded;
    int calls, readded_calls;
};

static apr_status_t free_other_pollcb_cb(void *baton,
                                         apr_pollfd_t *descriptor)
{
    struct cb_free_other *st = baton;
    apr_pollfd_t *other;
    apr_status_t rv;
    int i;

    if (descriptor == st->readded) {
        st->readded_calls++;
        return APR_SUCCESS;
    }
    if (st->calls++) {
        return APR_SUCCESS;
    }
    i = (descriptor == st->pfds[0]);
    other = st->pfds[i];
    rv = apr_pollcb_remove(st->pollcb, other);
    if (rv == APR_SUCCESS) {
        st->readded = malloc(sizeof(*other));
        if (!st->readded) {
            return APR_ENOMEM; /* failing the test's poll */
        }
        *st->readded = *other;
        memset(other, 0xa5, sizeof(*other));
        free(other);
        st->pfds[i] = NULL;
        rv = apr_pollcb_add(st->pollcb, st->readded);
    }
    return rv;
}

static void pollcb_free_other_in_cb(abts_case *tc, void *data)
{
    struct cb_free_other st;
    apr_pollfd_t pfds[2];
    readable_t r[2];
    apr_status_t rv;
    int i;

    memset(&st, 0, sizeof(st));
    if (!contract_pollcb_create(tc, &st.pollcb, 2, 0, data)) {
        return;
    }
    for (i = 0; i < 2; i++) {
        make_readable(tc, &r[i], &pfds[i], 0);
        pfds[i].reqevents = APR_POLLIN | APR_POLLONESHOT;
        /* malloc()ed, not from the pool: a read after free() shows in ASan */
        st.pfds[i] = malloc(sizeof(apr_pollfd_t));
        ABTS_PTR_NOTNULL(tc, st.pfds[i]);
        *st.pfds[i] = pfds[i];
    }
    wait_all_readable(tc, pfds, 2); /* reported by the same call */
    for (i = 0; i < 2; i++) {
        rv = apr_pollcb_add(st.pollcb, st.pfds[i]);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    }

    rv = apr_pollcb_poll(st.pollcb, apr_time_from_sec(1),
                         free_other_pollcb_cb, &st);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 1, st.calls);
    ABTS_INT_EQUAL(tc, 0, st.readded_calls);

    rv = apr_pollcb_poll(st.pollcb, apr_time_from_sec(1),
                         free_other_pollcb_cb, &st);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 1, st.calls);
    ABTS_INT_EQUAL(tc, 1, st.readded_calls);

    for (i = 0; i < 2; i++) {
        if (st.pfds[i]) {
            apr_pollcb_remove(st.pollcb, st.pfds[i]);
            free(st.pfds[i]);
        }
    }
    if (st.readded) {
        apr_pollcb_remove(st.pollcb, st.readded);
        free(st.readded);
    }
    for (i = 0; i < 2; i++) {
        close_readable(&r[i]);
    }
}

/* A descriptor polled for APR_POLLIN and APR_POLLOUT is ready for both.
 * Its callback removes it, scrubs and frees its apr_pollfd_t, and adds its
 * socket again with a new apr_pollfd_t.  The running call calls it back
 * once, though kqueue reports each filter (the second one for the removed
 * descriptor).  The next call calls the new one back.
 */
struct cb_in_out_readd {
    apr_pollcb_t *pollcb;
    apr_pollfd_t *pfd;
    apr_pollfd_t *readded;
    int calls, readded_calls;
};

static apr_status_t in_out_readd_pollcb_cb(void *baton,
                                           apr_pollfd_t *descriptor)
{
    struct cb_in_out_readd *st = baton;
    apr_status_t rv;

    if (descriptor == st->readded) {
        st->readded_calls++;
        return APR_SUCCESS;
    }
    if (st->calls++) {
        return APR_SUCCESS;
    }
    rv = apr_pollcb_remove(st->pollcb, descriptor);
    if (rv == APR_SUCCESS) {
        st->readded = malloc(sizeof(*descriptor));
        if (!st->readded) {
            return APR_ENOMEM; /* failing the test's poll */
        }
        *st->readded = *descriptor;
        memset(descriptor, 0xa5, sizeof(*descriptor));
        free(descriptor);
        st->pfd = NULL;
        rv = apr_pollcb_add(st->pollcb, st->readded);
    }
    return rv;
}

static void pollcb_in_out_readd_in_cb(abts_case *tc, void *data)
{
    struct cb_in_out_readd st;
    apr_pollfd_t pfd;
    readable_t r;
    apr_status_t rv;

    memset(&st, 0, sizeof(st));
    if (!contract_pollcb_create(tc, &st.pollcb, 1, 0, data)) {
        return;
    }
    make_readable(tc, &r, &pfd, 0); /* and writable */
    pfd.reqevents = APR_POLLIN | APR_POLLOUT;
    /* malloc()ed, not from the pool: a read after free() shows in ASan */
    st.pfd = malloc(sizeof(apr_pollfd_t));
    ABTS_PTR_NOTNULL(tc, st.pfd);
    *st.pfd = pfd;
    wait_all_readable(tc, &pfd, 1); /* both filters reported by one call */
    rv = apr_pollcb_add(st.pollcb, st.pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

    rv = apr_pollcb_poll(st.pollcb, apr_time_from_sec(1),
                         in_out_readd_pollcb_cb, &st);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 1, st.calls);
    ABTS_INT_EQUAL(tc, 0, st.readded_calls);

    rv = apr_pollcb_poll(st.pollcb, apr_time_from_sec(1),
                         in_out_readd_pollcb_cb, &st);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 1, st.calls);
    ABTS_TRUE(tc, st.readded_calls > 0);

    if (st.pfd) {
        apr_pollcb_remove(st.pollcb, st.pfd);
        free(st.pfd);
    }
    if (st.readded) {
        apr_pollcb_remove(st.pollcb, st.readded);
        free(st.readded);
    }
    close_readable(&r);
}

/* The callback returns an error for both ready descriptors, APR_POLLONESHOT
 * or APR_POLLET (reqevents).  Each call stops at the first callback, and the
 * next call reports the other descriptor (re-armed).  Each is called back
 * once in all.
 */
static apr_status_t error_pollcb_cb(void *baton, apr_pollfd_t *descriptor)
{
    int *calls = baton;

    calls[descriptor->client_data != NULL]++;
    return APR_EGENERAL;
}

static void cb_error_method(abts_case *tc, apr_int16_t reqevents, void *data)
{
    apr_pollcb_t *pcb;
    apr_pollfd_t pfds[2];
    readable_t r[2];
    apr_status_t rv;
    int i, calls[2] = { 0, 0 };

    if ((apr_poll_method_options(*(const apr_pollset_method_e *)data)
         & reqevents) != reqevents) {
        return;
    }
    if (!contract_pollcb_create(tc, &pcb, 2, 0, data)) {
        return;
    }
    for (i = 0; i < 2; i++) {
        make_readable(tc, &r[i], &pfds[i], 0);
        pfds[i].reqevents = APR_POLLIN | reqevents;
        pfds[i].client_data = i ? pcb : NULL;
    }
    wait_all_readable(tc, pfds, 2); /* reported by the same call */
    for (i = 0; i < 2; i++) {
        rv = apr_pollcb_add(pcb, &pfds[i]);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    }

    for (i = 0; i < 2; i++) {
        rv = apr_pollcb_poll(pcb, apr_time_from_sec(1), error_pollcb_cb,
                             calls);
        ABTS_INT_EQUAL(tc, APR_EGENERAL, rv);
        ABTS_INT_EQUAL(tc, i + 1, calls[0] + calls[1]);
    }
    rv = apr_pollcb_poll(pcb, apr_time_from_msec(10), error_pollcb_cb, calls);
    ABTS_INT_EQUAL(tc, 1, APR_STATUS_IS_TIMEUP(rv));
    ABTS_INT_EQUAL(tc, 1, calls[0]);
    ABTS_INT_EQUAL(tc, 1, calls[1]);

    for (i = 0; i < 2; i++) {
        apr_pollcb_remove(pcb, &pfds[i]);
        close_readable(&r[i]);
    }
}

static void pollcb_oneshot_cb_error(abts_case *tc, void *data)
{
    cb_error_method(tc, APR_POLLONESHOT, data);
}

static void pollcb_edge_cb_error(abts_case *tc, void *data)
{
    cb_error_method(tc, APR_POLLET, data);
}

/* A WAKEABLE pollcb is woken up before two APR_POLLONESHOT descriptors get
 * ready, so they're reported after the wakeup.  Both are called back, then
 * APR_EINTR is returned, with nothing left for the next call (none lost
 * while disarmed).  If the kernel reports the second one by the next call
 * only, it's called back then.
 */
static apr_status_t wakeup_ready_pollcb_cb(void *baton,
                                           apr_pollfd_t *descriptor)
{
    (*(int *)baton)++;
    return APR_SUCCESS;
}

static void pollcb_wakeup_ready(abts_case *tc, void *data)
{
    apr_pollcb_t *pcb;
    apr_pollfd_t pfds[2];
    readable_t r[2];
    apr_status_t rv;
    int i, calls = 0;

    if (!contract_pollcb_create(tc, &pcb, 2, APR_POLLSET_WAKEABLE, data)) {
        return;
    }
    rv = apr_pollcb_wakeup(pcb);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    for (i = 0; i < 2; i++) {
        make_readable(tc, &r[i], &pfds[i], 0);
        pfds[i].reqevents = APR_POLLIN | APR_POLLONESHOT;
        rv = apr_pollcb_add(pcb, &pfds[i]);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    }
    wait_all_readable(tc, pfds, 2);

    rv = apr_pollcb_poll(pcb, apr_time_from_sec(1), wakeup_ready_pollcb_cb,
                         &calls);
    ABTS_INT_EQUAL(tc, 1, APR_STATUS_IS_EINTR(rv));
    ABTS_ASSERT(tc, "called back with the wakeup", calls == 1 || calls == 2);
    if (calls == 1) {
        rv = apr_pollcb_poll(pcb, apr_time_from_sec(1),
                             wakeup_ready_pollcb_cb, &calls);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    }
    ABTS_INT_EQUAL(tc, 2, calls);
    rv = apr_pollcb_poll(pcb, apr_time_from_msec(10), wakeup_ready_pollcb_cb,
                         &calls);
    ABTS_INT_EQUAL(tc, 1, APR_STATUS_IS_TIMEUP(rv));
    ABTS_INT_EQUAL(tc, 2, calls);

    for (i = 0; i < 2; i++) {
        rv = apr_pollcb_remove(pcb, &pfds[i]);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
        close_readable(&r[i]);
    }
}

/* The callback calls apr_pollcb_poll() again, which fails with APR_EINVAL */
struct cb_reentrant {
    apr_pollcb_t *pollcb;
    apr_status_t rv;
    int calls;
};

static apr_status_t reentrant_pollcb_cb(void *baton, apr_pollfd_t *descriptor)
{
    struct cb_reentrant *st = baton;

    if (st->calls++ == 0) {
        st->rv = apr_pollcb_poll(st->pollcb, 0, reentrant_pollcb_cb, st);
    }
    return APR_SUCCESS;
}

static void pollcb_poll_in_cb(abts_case *tc, void *data)
{
    struct cb_reentrant st;
    apr_pollfd_t pfd;
    readable_t r;
    apr_status_t rv;

    memset(&st, 0, sizeof(st));
    if (!contract_pollcb_create(tc, &st.pollcb, 1, 0, data)) {
        return;
    }
    make_readable(tc, &r, &pfd, 0);
    pfd.reqevents = APR_POLLIN;
    rv = apr_pollcb_add(st.pollcb, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    wait_all_readable(tc, &pfd, 1);

    rv = apr_pollcb_poll(st.pollcb, apr_time_from_sec(1), reentrant_pollcb_cb,
                         &st);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 1, st.calls);
    ABTS_INT_EQUAL(tc, APR_EINVAL, st.rv);

    rv = apr_pollcb_remove(st.pollcb, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    close_readable(&r);
}

/* A WAKEABLE pollcb is woken up, then a descriptor is reported after the
 * wakeup and its callback returns an error.  The error is returned, and the
 * next call reports the wakeup (APR_EINTR).
 */
static apr_status_t failing_pollcb_cb(void *baton, apr_pollfd_t *descriptor)
{
    (*(int *)baton)++;
    return APR_EGENERAL;
}

static void pollcb_wakeup_cb_error(abts_case *tc, void *data)
{
    apr_pollcb_t *pcb;
    apr_pollfd_t pfd;
    readable_t r;
    apr_status_t rv;
    int calls = 0;

    if (!contract_pollcb_create(tc, &pcb, 2, APR_POLLSET_WAKEABLE, data)) {
        return;
    }
    rv = apr_pollcb_wakeup(pcb);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    make_readable(tc, &r, &pfd, 0);
    pfd.reqevents = APR_POLLIN | APR_POLLONESHOT;
    rv = apr_pollcb_add(pcb, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    wait_all_readable(tc, &pfd, 1);

    rv = apr_pollcb_poll(pcb, apr_time_from_sec(1), failing_pollcb_cb, &calls);
    ABTS_INT_EQUAL(tc, APR_EGENERAL, rv);
    ABTS_INT_EQUAL(tc, 1, calls);
    rv = apr_pollcb_poll(pcb, apr_time_from_msec(100), failing_pollcb_cb,
                         &calls);
    ABTS_INT_EQUAL(tc, 1, APR_STATUS_IS_EINTR(rv));
    ABTS_INT_EQUAL(tc, 1, calls);

    rv = apr_pollcb_remove(pcb, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    close_readable(&r);
}

/* APR_POLLEXCL descriptors, where the method honors it.  Level-triggered
 * and edge-triggered ones are added, called back, removed and added again.
 * An edge-triggered one not called back after a callback's error is
 * reported by the next call.
 */
static apr_status_t count_pollcb_cb(void *baton, apr_pollfd_t *descriptor)
{
    (*(int *)baton)++;
    return APR_SUCCESS;
}

static void pollcb_exclusive(abts_case *tc, void *data)
{
    static const apr_int16_t reqevents[2] = {
        APR_POLLIN | APR_POLLEXCL,
        APR_POLLIN | APR_POLLET | APR_POLLEXCL
    };
    apr_pollset_method_e m = *(const apr_pollset_method_e *)data;
    apr_pollcb_t *pcb;
    apr_pollfd_t pfd;
    readable_t r;
    apr_status_t rv;
    int i, calls;

    if (!(apr_poll_method_options(m) & APR_POLLEXCL)) {
        ABTS_NOT_IMPL(tc, apr_psprintf(p, "%s: no APR_POLLEXCL",
                                       apr_poll_method_name(m)));
        return;
    }
    if (!contract_pollcb_create(tc, &pcb, 2, 0, data)) {
        return;
    }
    for (i = 0; i < 2; i++) {
        make_readable(tc, &r, &pfd, 0);
        pfd.reqevents = reqevents[i];
        rv = apr_pollcb_add(pcb, &pfd);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
        wait_all_readable(tc, &pfd, 1);

        calls = 0;
        rv = apr_pollcb_poll(pcb, apr_time_from_sec(1), count_pollcb_cb,
                             &calls);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
        ABTS_INT_EQUAL(tc, 1, calls);
        rv = apr_pollcb_remove(pcb, &pfd);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
        rv = apr_pollcb_poll(pcb, apr_time_from_msec(10), count_pollcb_cb,
                             &calls);
        ABTS_INT_EQUAL(tc, 1, APR_STATUS_IS_TIMEUP(rv));
        ABTS_INT_EQUAL(tc, 1, calls);

        /* Added again, still readable */
        rv = apr_pollcb_add(pcb, &pfd);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
        rv = apr_pollcb_poll(pcb, apr_time_from_sec(1), count_pollcb_cb,
                             &calls);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
        ABTS_INT_EQUAL(tc, 2, calls);
        rv = apr_pollcb_remove(pcb, &pfd);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
        close_readable(&r);
    }

    cb_error_method(tc, APR_POLLET | APR_POLLEXCL, data);
}

/* The modes a descriptor can be added in: level-triggered, one-shot,
 * edge-triggered and exclusive (a hint, level-triggered where ignored)
 */
static const apr_int16_t readd_modes[] = {
    0, APR_POLLONESHOT, APR_POLLET, APR_POLLEXCL
};
#define NUM_READD_MODES (sizeof(readd_modes) / sizeof(readd_modes[0]))

static int readd_mode_supported(apr_pollset_method_e m, apr_int16_t mode)
{
    apr_int16_t strict = mode & (APR_POLLONESHOT | APR_POLLET);

    return (apr_poll_method_options(m) & strict) == strict;
}

/* A descriptor changes its mode by a remove then an add: whatever the mode
 * it was added in, it is then polled in the new one, level-triggered and
 * exclusive ones returned again while ready, one-shot and edge-triggered
 * ones once.
 */
static void pollcb_readd_after_remove(abts_case *tc, void *data)
{
    apr_pollset_method_e m = *(const apr_pollset_method_e *)data;
    apr_pollcb_t *pcb;
    apr_pollfd_t pfd;
    readable_t r;
    apr_status_t rv;
    int i, j, calls;

    if (!contract_pollcb_create(tc, &pcb, 2, 0, data)) {
        return;
    }
    make_readable(tc, &r, &pfd, 0); /* stays readable */
    wait_all_readable(tc, &pfd, 1);

    for (i = 0; i < (int)NUM_READD_MODES; i++) {
        for (j = 0; j < (int)NUM_READD_MODES; j++) {
            if (!readd_mode_supported(m, readd_modes[i])
                || !readd_mode_supported(m, readd_modes[j])) {
                continue;
            }
            pfd.reqevents = APR_POLLIN | readd_modes[i];
            rv = apr_pollcb_add(pcb, &pfd);
            ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
            calls = 0;
            rv = apr_pollcb_poll(pcb, apr_time_from_sec(1), count_pollcb_cb,
                                 &calls);
            ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
            ABTS_INT_EQUAL(tc, 1, calls);
            /* APR_NOTFOUND possibly for a one-shot one returned */
            rv = apr_pollcb_remove(pcb, &pfd);
            ABTS_ASSERT(tc, "remove", rv == APR_SUCCESS || rv == APR_NOTFOUND);

            pfd.reqevents = APR_POLLIN | readd_modes[j];
            rv = apr_pollcb_add(pcb, &pfd);
            ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
            calls = 0;
            rv = apr_pollcb_poll(pcb, apr_time_from_sec(1), count_pollcb_cb,
                                 &calls);
            ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
            ABTS_INT_EQUAL(tc, 1, calls);
            rv = apr_pollcb_poll(pcb, apr_time_from_msec(10), count_pollcb_cb,
                                 &calls);
            if (readd_modes[j] & (APR_POLLONESHOT | APR_POLLET)) {
                ABTS_INT_EQUAL(tc, 1, APR_STATUS_IS_TIMEUP(rv));
                ABTS_INT_EQUAL(tc, 1, calls);
            }
            else {
                ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
                ABTS_INT_EQUAL(tc, 2, calls);
            }
            rv = apr_pollcb_remove(pcb, &pfd);
            ABTS_ASSERT(tc, "remove", rv == APR_SUCCESS || rv == APR_NOTFOUND);
        }
    }
    close_readable(&r);
}

/* pollcb_readd_after_remove() for a pollset of method m */
static void readd_after_remove_method(abts_case *tc, apr_pollset_method_e m,
                                      int *n)
{
    apr_pollset_t *pollset;
    apr_pollfd_t pfd;
    readable_t r;
    apr_status_t rv;
    apr_int32_t num;
    const apr_pollfd_t *descriptors;
    int i, j;

    rv = apr_pollset_create_ex(&pollset, 2, p, APR_POLLSET_NODEFAULT, m);
    if (rv != APR_SUCCESS) {
        return;
    }
    ++*n;
    make_readable(tc, &r, &pfd, 0); /* stays readable */
    wait_all_readable(tc, &pfd, 1);

    for (i = 0; i < (int)NUM_READD_MODES; i++) {
        for (j = 0; j < (int)NUM_READD_MODES; j++) {
            if (!readd_mode_supported(m, readd_modes[i])
                || !readd_mode_supported(m, readd_modes[j])) {
                continue;
            }
            pfd.reqevents = APR_POLLIN | readd_modes[i];
            rv = apr_pollset_add(pollset, &pfd);
            ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
            rv = apr_pollset_poll(pollset, apr_time_from_sec(1), &num,
                                  &descriptors);
            ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
            ABTS_INT_EQUAL(tc, 1, num);
            /* APR_NOTFOUND possibly for a one-shot one returned */
            rv = apr_pollset_remove(pollset, &pfd);
            ABTS_ASSERT(tc, "remove", rv == APR_SUCCESS || rv == APR_NOTFOUND);

            pfd.reqevents = APR_POLLIN | readd_modes[j];
            rv = apr_pollset_add(pollset, &pfd);
            ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
            rv = apr_pollset_poll(pollset, apr_time_from_sec(1), &num,
                                  &descriptors);
            ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
            ABTS_INT_EQUAL(tc, 1, num);
            rv = apr_pollset_poll(pollset, apr_time_from_msec(10), &num,
                                  &descriptors);
            if (readd_modes[j] & (APR_POLLONESHOT | APR_POLLET)) {
                ABTS_INT_EQUAL(tc, 1, APR_STATUS_IS_TIMEUP(rv));
            }
            else {
                ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
                ABTS_INT_EQUAL(tc, 1, num);
            }
            rv = apr_pollset_remove(pollset, &pfd);
            ABTS_ASSERT(tc, "remove", rv == APR_SUCCESS || rv == APR_NOTFOUND);
        }
    }
    close_readable(&r);
    apr_pollset_destroy(pollset);
}

static void pollset_readd_after_remove(abts_case *tc, void *data)
{
    int i, n = 0;

    for (i = 0; i < NUM_POLLSET_METHODS; i++) {
        readd_after_remove_method(tc, pollset_methods[i], &n);
    }
    if (!n) {
        ABTS_NOT_IMPL(tc, "no pollset method");
    }
}

/* The calls and the returned events of the edge_events tests */
struct edge_events {
    int calls;
    apr_int16_t rtnevents;
};

static apr_status_t edge_events_pollcb_cb(void *baton,
                                          apr_pollfd_t *descriptor)
{
    struct edge_events *st = baton;

    st->calls++;
    st->rtnevents = descriptor->rtnevents;
    return APR_SUCCESS;
}

/* An edge-triggered descriptor added again edge-triggered with other events,
 * without a remove, is returned for the new events only, once.
 */
static void pollcb_edge_readd(abts_case *tc, void *data)
{
    apr_pollset_method_e m = *(const apr_pollset_method_e *)data;
    struct edge_events st = { 0 };
    apr_pollcb_t *pcb;
    apr_pollfd_t pfd;
    readable_t r;
    apr_status_t rv;

    if (!(apr_poll_method_options(m) & APR_POLLET)) {
        ABTS_NOT_IMPL(tc, apr_psprintf(p, "%s: no APR_POLLET",
                                       apr_poll_method_name(m)));
        return;
    }
    if (!contract_pollcb_create(tc, &pcb, 2, 0, data)) {
        return;
    }
    make_readable(tc, &r, &pfd, 0); /* and writable */
    wait_all_readable(tc, &pfd, 1);
    pfd.reqevents = APR_POLLIN | APR_POLLET;
    rv = apr_pollcb_add(pcb, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_pollcb_poll(pcb, apr_time_from_sec(1), edge_events_pollcb_cb,
                         &st);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 1, st.calls);
    ABTS_INT_EQUAL(tc, APR_POLLIN, st.rtnevents & (APR_POLLIN | APR_POLLOUT));

    pfd.reqevents = APR_POLLOUT | APR_POLLET;
    rv = apr_pollcb_add(pcb, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_pollcb_poll(pcb, apr_time_from_sec(1), edge_events_pollcb_cb,
                         &st);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 2, st.calls);
    ABTS_INT_EQUAL(tc, APR_POLLOUT, st.rtnevents & (APR_POLLIN | APR_POLLOUT));
    rv = apr_pollcb_poll(pcb, apr_time_from_msec(10), edge_events_pollcb_cb,
                         &st);
    ABTS_INT_EQUAL(tc, 1, APR_STATUS_IS_TIMEUP(rv));
    ABTS_INT_EQUAL(tc, 2, st.calls);

    rv = apr_pollcb_remove(pcb, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    close_readable(&r);
}

/* pollcb_edge_readd() for a pollset of method m */
static void edge_readd_method(abts_case *tc, apr_pollset_method_e m, int *n)
{
    apr_pollset_t *pollset;
    apr_pollfd_t pfd;
    readable_t r;
    apr_status_t rv;
    apr_int32_t num;
    const apr_pollfd_t *descriptors;

    if (!(apr_poll_method_options(m) & APR_POLLET)) {
        return;
    }
    rv = apr_pollset_create_ex(&pollset, 2, p, APR_POLLSET_NODEFAULT, m);
    if (rv != APR_SUCCESS) {
        return;
    }
    ++*n;
    make_readable(tc, &r, &pfd, 0); /* and writable */
    wait_all_readable(tc, &pfd, 1);
    pfd.reqevents = APR_POLLIN | APR_POLLET;
    rv = apr_pollset_add(pollset, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_pollset_poll(pollset, apr_time_from_sec(1), &num, &descriptors);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 1, num);
    if (rv == APR_SUCCESS && num == 1) {
        ABTS_INT_EQUAL(tc, APR_POLLIN,
                       descriptors[0].rtnevents & (APR_POLLIN | APR_POLLOUT));
    }

    pfd.reqevents = APR_POLLOUT | APR_POLLET;
    rv = apr_pollset_add(pollset, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_pollset_poll(pollset, apr_time_from_sec(1), &num, &descriptors);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 1, num);
    if (rv == APR_SUCCESS && num == 1) {
        ABTS_INT_EQUAL(tc, APR_POLLOUT,
                       descriptors[0].rtnevents & (APR_POLLIN | APR_POLLOUT));
    }
    rv = apr_pollset_poll(pollset, apr_time_from_msec(10), &num,
                          &descriptors);
    ABTS_INT_EQUAL(tc, 1, APR_STATUS_IS_TIMEUP(rv));

    rv = apr_pollset_remove(pollset, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    close_readable(&r);
    apr_pollset_destroy(pollset);
}

static void pollset_edge_readd(abts_case *tc, void *data)
{
    int i, n = 0;

    for (i = 0; i < NUM_POLLSET_METHODS; i++) {
        edge_readd_method(tc, pollset_methods[i], &n);
    }
    if (!n) {
        ABTS_NOT_IMPL(tc, "APR_POLLET not supported by any method's pollset here");
    }
}

#if APR_HAVE_UNISTD_H && !defined(WIN32)
/* A socket at the free fd, a dup of s, or NULL */
static apr_socket_t *dup_socket_at(apr_socket_t *s, int fd)
{
    apr_os_sock_t sd;
    apr_socket_t *ds = NULL;

    if (fcntl(fd, F_GETFD) != -1 || errno != EBADF) {
        return NULL; /* not free */
    }
    if (apr_os_sock_get(&sd, s) != APR_SUCCESS || dup2(sd, fd) != fd) {
        return NULL;
    }
    sd = fd;
    if (apr_os_sock_put(&ds, &sd, p) != APR_SUCCESS) {
        close(fd);
        return NULL;
    }
    return ds;
}

/* Descriptors at high fds, in their own slots' pages (allocated by the
 * first add of one of their fds, freed once none is in the pollcb), are
 * called back, removed and added again.  Then a callback removes one whose
 * report follows in the batch and adds it again, its page freed and
 * allocated again.  That report is not called back, and the next call
 * reports the descriptor added again.
 */
struct cb_high_fds {
    apr_pollcb_t *pollcb;
    apr_pollfd_t *low, *high, *readded;
    int calls[2], readded_calls, high_first;
};

static apr_status_t high_fds_pollcb_cb(void *baton, apr_pollfd_t *descriptor)
{
    struct cb_high_fds *st = baton;

    if (descriptor == st->readded) {
        st->readded_calls++;
    }
    else if (descriptor == st->high) {
        st->high_first = 1;
    }
    else if (descriptor == st->low) {
        apr_pollcb_remove(st->pollcb, st->high);
        *st->readded = *st->high;
        apr_pollcb_add(st->pollcb, st->readded);
    }
    else {
        st->calls[descriptor->client_data != NULL]++;
    }
    return APR_SUCCESS;
}

static void pollcb_high_fds(abts_case *tc, void *data)
{
    struct cb_high_fds st;
    apr_pollfd_t pfds[2], pfd_low, pfd_readded;
    apr_socket_t *ds[2] = { NULL, NULL };
    readable_t r[3];
    struct rlimit rl;
    apr_status_t rv;
    int i, fds[2];

    if (getrlimit(RLIMIT_NOFILE, &rl) != 0) {
        ABTS_NOT_IMPL(tc, "getrlimit(RLIMIT_NOFILE) failed");
        return;
    }
    fds[0] = (rl.rlim_cur == RLIM_INFINITY || rl.rlim_cur > 10000)
             ? 10000 : (int)rl.rlim_cur - 1;
    fds[1] = fds[0] - 300; /* another page */
    if (fds[1] < 512) {
        ABTS_NOT_IMPL(tc, "RLIMIT_NOFILE too low for high fds");
        return;
    }
    memset(&st, 0, sizeof(st));
    memset(pfds, 0, sizeof(pfds));
    memset(&pfd_low, 0, sizeof(pfd_low));
    memset(&pfd_readded, 0, sizeof(pfd_readded));
    if (!contract_pollcb_create(tc, &st.pollcb, 4, 0, data)) {
        return;
    }
    for (i = 0; i < 3; i++) {
        make_readable(tc, &r[i], i ? &pfds[i - 1] : &pfd_low, 0);
    }
    for (i = 0; i < 2; i++) {
        ds[i] = dup_socket_at(r[i + 1].srd, fds[i]);
        if (!ds[i]) {
            ABTS_NOT_IMPL(tc, apr_psprintf(p, "fd %d not available", fds[i]));
            goto out;
        }
        pfds[i].desc.s = ds[i];
        pfds[i].reqevents = APR_POLLIN;
        pfds[i].client_data = i ? st.pollcb : NULL;
    }
    /* select refuses the fds beyond FD_SETSIZE */
    if (*(const apr_pollset_method_e *)data == APR_POLLSET_SELECT
        && fds[1] >= FD_SETSIZE) {
        for (i = 0; i < 2; i++) {
            rv = apr_pollcb_add(st.pollcb, &pfds[i]);
            ABTS_INT_EQUAL(tc, APR_EBADF, rv);
        }
        goto out;
    }

    /* Both called back, removed, one added again */
    wait_all_readable(tc, pfds, 2);
    for (i = 0; i < 2; i++) {
        rv = apr_pollcb_add(st.pollcb, &pfds[i]);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    }
    rv = apr_pollcb_poll(st.pollcb, apr_time_from_sec(1), high_fds_pollcb_cb,
                         &st);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 1, st.calls[0]);
    ABTS_INT_EQUAL(tc, 1, st.calls[1]);
    for (i = 0; i < 2; i++) {
        rv = apr_pollcb_remove(st.pollcb, &pfds[i]);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    }
    rv = apr_pollcb_remove(st.pollcb, &pfds[0]);
    ABTS_INT_EQUAL(tc, APR_NOTFOUND, rv);
    rv = apr_pollcb_poll(st.pollcb, apr_time_from_msec(10), high_fds_pollcb_cb,
                         &st);
    ABTS_INT_EQUAL(tc, 1, APR_STATUS_IS_TIMEUP(rv));
    rv = apr_pollcb_add(st.pollcb, &pfds[0]);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_pollcb_poll(st.pollcb, apr_time_from_sec(1), high_fds_pollcb_cb,
                         &st);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 2, st.calls[0]);
    ABTS_INT_EQUAL(tc, 1, st.calls[1]);
    rv = apr_pollcb_remove(st.pollcb, &pfds[0]);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

    /* The low fd is reported first (added first).  Its callback removes
     * the high one and adds it again.
     */
    st.low = &pfd_low;
    st.high = &pfds[0];
    st.readded = &pfd_readded;
    pfd_low.reqevents = APR_POLLIN | APR_POLLONESHOT;
    pfds[0].reqevents = APR_POLLIN | APR_POLLONESHOT;
    rv = apr_pollcb_add(st.pollcb, &pfd_low);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_pollcb_add(st.pollcb, &pfds[0]);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_pollcb_poll(st.pollcb, apr_time_from_sec(1), high_fds_pollcb_cb,
                         &st);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 0, st.high_first);
    ABTS_INT_EQUAL(tc, 0, st.readded_calls);
    rv = apr_pollcb_poll(st.pollcb, apr_time_from_sec(1), high_fds_pollcb_cb,
                         &st);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 1, st.readded_calls);
    rv = apr_pollcb_remove(st.pollcb, &pfd_readded);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_pollcb_remove(st.pollcb, &pfd_low);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

out:
    for (i = 0; i < 2; i++) {
        if (ds[i]) {
            apr_socket_close(ds[i]);
        }
    }
    for (i = 0; i < 3; i++) {
        close_readable(&r[i]);
    }
}
#endif /* APR_HAVE_UNISTD_H && !WIN32 */

#if APR_HAS_THREADS
struct pollcb_threadsafe_poller {
    apr_pollcb_t *pollcb;
    volatile int got;
    volatile int stop;
};

static apr_status_t threadsafe_pollcb_cb(void *baton, apr_pollfd_t *descriptor)
{
    struct pollcb_threadsafe_poller *poller = baton;

    if (descriptor->client_data == poller) {
        poller->got = 1;
    }
    return APR_SUCCESS;
}

static void * APR_THREAD_FUNC threadsafe_pollcb_poll(apr_thread_t *thd,
                                                     void *data)
{
    struct pollcb_threadsafe_poller *poller = data;

    /* Until the descriptor added meanwhile is called back, without a
     * timeout.  Only the add ends the first poll, or else the watchdog's stop.
     */
    while (!poller->got && !poller->stop) {
        apr_pollcb_poll(poller->pollcb, -1, threadsafe_pollcb_cb, poller);
    }
    apr_thread_exit(thd, APR_SUCCESS);
    return NULL;
}

/* A readable descriptor added to a THREADSAFE and WAKEABLE pollcb while
 * another thread polls it is called back in that thread.  A socket, or a
 * pipe with use_pipe where files are pollable.
 */
static void threadsafe_add_method(abts_case *tc, int use_pipe, void *data)
{
    struct pollcb_threadsafe_poller poller;
    apr_status_t rv, retval;
    apr_thread_t *thd;
    apr_pollfd_t pfd;
    apr_interval_time_t deadline;
    readable_t r;

    if (!contract_pollcb_create(tc, &poller.pollcb, 2,
                                APR_POLLSET_THREADSAFE | APR_POLLSET_WAKEABLE,
                                data)) {
        return;
    }
    poller.got = 0;
    poller.stop = 0;

    make_readable(tc, &r, &pfd, use_pipe);
    pfd.reqevents = APR_POLLIN;
    pfd.client_data = &poller;

    rv = apr_thread_create(&thd, NULL, threadsafe_pollcb_poll, &poller, p);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    apr_sleep(apr_time_from_msec(20)); /* let it poll */

    /* Added while the other thread polls */
    rv = apr_pollcb_add(poller.pollcb, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

    /* The watchdog stops the poller if not called back within seconds */
    deadline = apr_time_monotonic() + apr_time_from_sec(5);
    while (!poller.got && apr_time_monotonic() < deadline) {
        apr_sleep(apr_time_from_msec(1));
    }
    ABTS_INT_EQUAL(tc, 1, poller.got);
    poller.stop = 1;
    apr_pollcb_wakeup(poller.pollcb);
    apr_thread_join(&retval, thd);

    rv = apr_pollcb_remove(poller.pollcb, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    close_readable(&r);
}

static void pollcb_threadsafe(abts_case *tc, void *data)
{
    threadsafe_add_method(tc, 0, data);
#if APR_FILES_AS_SOCKETS
    threadsafe_add_method(tc, 1, data);
#endif
}

#define PCB_REMOVE_CLOSE_NUM 200

struct pollcb_remove_close_poller {
    apr_pollcb_t *pollcb;
    volatile int stop;
    apr_status_t failed;
    volatile int called;
    volatile int removed_called; /* removed descriptors called back */
};

/* The descriptors in the pollcb have the poller as client_data, cleared
 * once removed
 */
static apr_status_t remove_close_pollcb_cb(void *baton,
                                           apr_pollfd_t *descriptor)
{
    struct pollcb_remove_close_poller *poller = baton;

    if (descriptor->client_data != poller) {
        poller->removed_called++;
    }
    poller->called++;
    apr_sleep(100); /* the next ones called back later */
    return APR_SUCCESS;
}

static void * APR_THREAD_FUNC remove_close_pollcb_poll(apr_thread_t *thd,
                                                       void *data)
{
    struct pollcb_remove_close_poller *poller = data;
    apr_status_t rv;

    while (!poller->stop) {
        rv = apr_pollcb_poll(poller->pollcb, apr_time_from_msec(10),
                             remove_close_pollcb_cb, poller);
        if (rv != APR_SUCCESS && rv != APR_EINTR && !APR_STATUS_IS_TIMEUP(rv)
            && poller->failed == APR_SUCCESS) {
            poller->failed = rv;
        }
    }
    apr_thread_exit(thd, APR_SUCCESS);
    return NULL;
}

/* Readable sockets are added to a pollcb (APR_POLLSET_THREADSAFE is implied,
 * so not given), then removed and closed while another thread polls it,
 * behind two other readable sockets.  The polls don't fail, and no callback
 * of a removed descriptor starts once apr_pollcb_remove() has returned.
 */
static void pollcb_threadsafe_remove_close(abts_case *tc, void *data)
{
    struct pollcb_remove_close_poller poller;
    apr_pollfd_t *pfds, bg_pfds[2];
    readable_t bg[2];
    apr_status_t rv, retval;
    apr_thread_t *thd;
    int i;

    memset(&poller, 0, sizeof(poller));
    if (!contract_pollcb_create(tc, &poller.pollcb, 4, 0, data)) {
        return;
    }

    for (i = 0; i < 2; i++) {
        make_readable(tc, &bg[i], &bg_pfds[i], 0);
        bg_pfds[i].reqevents = APR_POLLIN;
        bg_pfds[i].client_data = &poller;
        rv = apr_pollcb_add(poller.pollcb, &bg_pfds[i]);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    }

    rv = apr_thread_create(&thd, NULL, remove_close_pollcb_poll, &poller, p);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

    /* Each its own (the pollcb keeps the caller's descriptor) */
    pfds = apr_pcalloc(p, PCB_REMOVE_CLOSE_NUM * sizeof(apr_pollfd_t));
    for (i = 0; i < PCB_REMOVE_CLOSE_NUM; i++) {
        apr_pollfd_t *pfd = &pfds[i];
        apr_socket_t *rd, *wr;
        apr_size_t len = 1;

        make_socket_pair(tc, &rd, &wr);
        rv = apr_socket_send(wr, "x", &len);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
        pfd->desc_type = APR_POLL_SOCKET;
        pfd->desc.s = rd;
        pfd->reqevents = APR_POLLIN;
        pfd->client_data = &poller;
        rv = apr_pollcb_add(poller.pollcb, pfd);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
        apr_sleep(apr_time_from_msec(1)); /* let it poll it */
        rv = apr_pollcb_remove(poller.pollcb, pfd);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
        pfd->client_data = NULL;
        apr_socket_close(rd);
        apr_socket_close(wr);
    }

    poller.stop = 1;
    apr_thread_join(&retval, thd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, poller.failed);
    ABTS_ASSERT(tc, "descriptors called back", poller.called > 0);
    ABTS_INT_EQUAL(tc, 0, poller.removed_called);
    for (i = 0; i < 2; i++) {
        rv = apr_pollcb_remove(poller.pollcb, &bg_pfds[i]);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
        close_readable(&bg[i]);
    }
}

/* A pollcb polled by another thread, whose callback for the readable
 * descriptor pfds[0] blocks (until released, or for 100 ms once the main
 * thread is about to remove the descriptor)
 */
struct pollcb_blocking_poller {
    apr_pollcb_t *pollcb;
    apr_pollfd_t pfds[2];
    readable_t r[2];
    apr_thread_t *thd;
    int release_wait;           /* block until released, else until 100 ms
                                 * after removing is set
                                 */
    volatile int stop;
    volatile int entered;       /* pfds[0]'s callback started */
    volatile int returned;      /* pfds[0]'s callback about to return */
    volatile int release;
    volatile int removing;      /* pfds[0] about to be removed */
    volatile int calls;         /* pfds[0]'s callbacks */
    volatile int other_calls;   /* pfds[1]'s callbacks */
};

static apr_status_t blocking_pollcb_cb(void *baton, apr_pollfd_t *descriptor)
{
    struct pollcb_blocking_poller *poller = baton;
    apr_interval_time_t deadline = apr_time_monotonic() + apr_time_from_sec(5);

    if (descriptor != &poller->pfds[0]) {
        poller->other_calls++;
        return APR_SUCCESS;
    }
    poller->calls++;
    poller->entered = 1;
    while (!(poller->release_wait ? poller->release : poller->removing)
           && apr_time_monotonic() < deadline) {
        apr_sleep(apr_time_from_msec(1));
    }
    if (!poller->release_wait) {
        apr_sleep(apr_time_from_msec(100)); /* removing meanwhile */
    }
    poller->returned = 1;
    return APR_SUCCESS;
}

static void * APR_THREAD_FUNC blocking_pollcb_poll(apr_thread_t *thd,
                                                   void *data)
{
    struct pollcb_blocking_poller *poller = data;

    while (!poller->stop) {
        apr_pollcb_poll(poller->pollcb, apr_time_from_msec(10),
                        blocking_pollcb_cb, poller);
    }
    apr_thread_exit(thd, APR_SUCCESS);
    return NULL;
}

/* Start polling, pfds[0] readable (and pfds[1] too, if other), and wait for
 * pfds[0]'s callback to start.  Returns 0 if the method data is unavailable.
 */
static int blocking_poller_start(abts_case *tc,
                                 struct pollcb_blocking_poller *poller,
                                 int release_wait, int other, void *data)
{
    apr_interval_time_t deadline;
    apr_status_t rv;
    int i;

    memset(poller, 0, sizeof(*poller));
    if (!contract_pollcb_create(tc, &poller->pollcb, 2, 0, data)) {
        return 0;
    }
    poller->release_wait = release_wait;
    for (i = 0; i < 1 + !!other; i++) {
        make_readable(tc, &poller->r[i], &poller->pfds[i], 0);
        poller->pfds[i].reqevents = APR_POLLIN;
        rv = apr_pollcb_add(poller->pollcb, &poller->pfds[i]);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    }

    rv = apr_thread_create(&poller->thd, NULL, blocking_pollcb_poll, poller,
                           p);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    deadline = apr_time_monotonic() + apr_time_from_sec(5);
    while (!poller->entered && apr_time_monotonic() < deadline) {
        apr_sleep(apr_time_from_msec(1));
    }
    ABTS_INT_EQUAL(tc, 1, poller->entered);
    return 1;
}

static void blocking_poller_stop(abts_case *tc,
                                 struct pollcb_blocking_poller *poller,
                                 int other)
{
    apr_status_t retval;
    int i;

    poller->release = 1;
    poller->stop = 1;
    apr_thread_join(&retval, poller->thd);
    for (i = 0; i < 1 + !!other; i++) {
        apr_pollcb_remove(poller->pollcb, &poller->pfds[i]);
        close_readable(&poller->r[i]);
    }
}

/* Removing the descriptor whose callback runs in the polling thread waits
 * for the callback to return, and it's not called back afterwards (though
 * still readable).
 */
static void pollcb_remove_waits_cb(abts_case *tc, void *data)
{
    struct pollcb_blocking_poller poller;
    apr_status_t rv;
    int calls;

    if (!blocking_poller_start(tc, &poller, 0, 0, data)) {
        return;
    }

    /* The callback runs until 100 ms after removing is set */
    ABTS_INT_EQUAL(tc, 0, poller.returned);
    poller.removing = 1;
    rv = apr_pollcb_remove(poller.pollcb, &poller.pfds[0]);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 1, poller.returned);
    calls = poller.calls;

    apr_sleep(apr_time_from_msec(50)); /* polled again */
    ABTS_INT_EQUAL(tc, calls, poller.calls);

    blocking_poller_stop(tc, &poller, 0);
    ABTS_INT_EQUAL(tc, calls, poller.calls);
}

/* Removing or adding another descriptor while a callback runs in the polling
 * thread doesn't wait for it to return.
 */
static void pollcb_remove_other_no_wait(abts_case *tc, void *data)
{
    struct pollcb_blocking_poller poller;
    apr_status_t rv;

    if (!blocking_poller_start(tc, &poller, 1, 1, data)) {
        return;
    }

    rv = apr_pollcb_remove(poller.pollcb, &poller.pfds[1]);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 0, poller.returned);
    rv = apr_pollcb_add(poller.pollcb, &poller.pfds[1]);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 0, poller.returned);

    /* Released, the next callbacks of pfds[0] return at once */
    poller.release = 1;
    rv = apr_pollcb_remove(poller.pollcb, &poller.pfds[0]);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 1, poller.returned);

    blocking_poller_stop(tc, &poller, 1);
}

/* The APR_POLLONESHOT callback consumes what it reads, gets more to read
 * (the descriptor stays ready) and re-arms its descriptor with
 * apr_pollcb_add() before returning, while another thread removes it.
 * apr_pollcb_remove() returns after that callback, and the descriptor is not
 * called back afterwards (though readable).
 */
struct pollcb_rearm_poller {
    apr_pollcb_t *pollcb;
    apr_pollfd_t pfd;
    readable_t r;
    volatile int stop;
    volatile int entered;
    volatile int removed;
    volatile int calls_after_remove;
};

static apr_status_t rearm_pollcb_cb(void *baton, apr_pollfd_t *descriptor)
{
    struct pollcb_rearm_poller *poller = baton;
    char buf[64];
    apr_size_t len = sizeof(buf);

    if (poller->removed) {
        poller->calls_after_remove++;
    }
    poller->entered = 1;
    apr_socket_recv(descriptor->desc.s, buf, &len);
    len = 1;
    apr_socket_send(poller->r.swr, "x", &len);
    apr_sleep(apr_time_from_msec(10)); /* removed meanwhile */
    return apr_pollcb_add(poller->pollcb, descriptor);
}

static void * APR_THREAD_FUNC rearm_pollcb_poll(apr_thread_t *thd, void *data)
{
    struct pollcb_rearm_poller *poller = data;

    while (!poller->stop) {
        apr_pollcb_poll(poller->pollcb, apr_time_from_msec(10),
                        rearm_pollcb_cb, poller);
    }
    apr_thread_exit(thd, APR_SUCCESS);
    return NULL;
}

static void pollcb_remove_rearmed_in_cb(abts_case *tc, void *data)
{
    struct pollcb_rearm_poller poller;
    apr_status_t rv, retval;
    apr_thread_t *thd;
    apr_interval_time_t deadline, start;

    memset(&poller, 0, sizeof(poller));
    if (!contract_pollcb_create(tc, &poller.pollcb, 1,
                                APR_POLLSET_THREADSAFE, data)) {
        return;
    }
    make_readable(tc, &poller.r, &poller.pfd, 0);
    poller.pfd.reqevents = APR_POLLIN | APR_POLLONESHOT;
    rv = apr_pollcb_add(poller.pollcb, &poller.pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

    rv = apr_thread_create(&thd, NULL, rearm_pollcb_poll, &poller, p);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    deadline = apr_time_monotonic() + apr_time_from_sec(5);
    while (!poller.entered && apr_time_monotonic() < deadline) {
        apr_sleep(apr_time_from_msec(1));
    }
    ABTS_INT_EQUAL(tc, 1, poller.entered);

    start = apr_time_monotonic();
    rv = apr_pollcb_remove(poller.pollcb, &poller.pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    poller.removed = 1;
    ABTS_ASSERT(tc, "remove returned within 1 s",
                apr_time_monotonic() - start < apr_time_from_sec(1));
    apr_sleep(apr_time_from_msec(100)); /* polled again */

    poller.stop = 1;
    apr_thread_join(&retval, thd);
    ABTS_INT_EQUAL(tc, 0, poller.calls_after_remove);
    close_readable(&poller.r);
}

/* Thread T removes descriptor D while D's callback runs.  The callback
 * removes and closes D, and another thread adds a new socket U, trying to
 * give it D's descriptor value.  U stays in the pollcb once T's remove
 * returned, since only a re-add by D's callback itself is removed again.
 * The reuse of D's value matters for the methods keyed by fd (the slots of
 * apr_arch_poll_slots.h) and for AFD, whose elements are hashed by SOCKET
 * value, not for poll and select, keyed by the socket pointer.  It is tried,
 * not guaranteed.  Windows doesn't reuse SOCKET handles lowest first, so
 * the collision may not be produced there.  That is logged, and U checked
 * anyway.
 */
struct pollcb_reused_fd {
    apr_pollcb_t *pollcb;
    apr_pool_t *upool;
    apr_pollfd_t pfd_d, pfd_u;
    apr_socket_t *d_rd, *d_wr, *sender, *u;
    apr_sockaddr_t *u_sa;
    apr_os_sock_t d_fd, u_fd;
    int rearm;      /* the new socket one-shot, re-armed by its callback */
    int cpu;        /* the CPU of the threads, -1 for any */
    apr_status_t u_rv, remove_rv, cb_remove_rv;
    volatile int entered, removing, u_go, u_done, stop, u_calls, d_calls;
};

/* Run the calling thread on cpu (if not -1), and if idle only while the
 * other threads of that CPU sleep (Linux only)
 */
static void reused_fd_sched(int cpu, int idle)
{
#if defined(__linux__) && defined(SCHED_IDLE)
    if (cpu >= 0) {
        cpu_set_t set;

        CPU_ZERO(&set);
        CPU_SET(cpu, &set);
        sched_setaffinity(0, sizeof(set), &set);
    }
    if (idle) {
        struct sched_param sp;

        memset(&sp, 0, sizeof(sp));
        sched_setscheduler(0, SCHED_IDLE, &sp);
    }
#endif
}

/* A CPU the calling thread may run on, -1 if unknown */
static int reused_fd_cpu(void)
{
#if defined(__linux__) && defined(SCHED_IDLE)
    cpu_set_t set;
    int i;

    if (sched_getaffinity(0, sizeof(set), &set) == 0) {
        for (i = 0; i < CPU_SETSIZE; i++) {
            if (CPU_ISSET(i, &set)) {
                return i;
            }
        }
    }
#endif
    return -1;
}

static apr_status_t reused_fd_pollcb_cb(void *baton, apr_pollfd_t *descriptor)
{
    struct pollcb_reused_fd *st = baton;
    apr_interval_time_t deadline = apr_time_monotonic() + apr_time_from_sec(5);

    if (descriptor == &st->pfd_u) {
        char buf[8];
        apr_size_t len = sizeof(buf);

        st->u_calls++;
        apr_socket_recv(st->u, buf, &len);
        if (st->rearm) {
            apr_sleep(apr_time_from_msec(50)); /* T may run meanwhile */
            apr_pollcb_add(st->pollcb, &st->pfd_u);
        }
        return APR_SUCCESS;
    }
    if (st->d_calls++) {
        return APR_SUCCESS;
    }
    st->entered = 1;
    while (!st->removing && apr_time_monotonic() < deadline) {
        apr_sleep(apr_time_from_msec(1));
    }
    apr_sleep(apr_time_from_msec(50)); /* T waits in the remove */
    st->cb_remove_rv = apr_pollcb_remove(st->pollcb, descriptor);
    apr_socket_close(st->d_rd);
    st->u_go = 1;
    while (!st->u_done && apr_time_monotonic() < deadline) {
        apr_sleep(apr_time_from_msec(1));
    }
    return APR_SUCCESS;
}

static void * APR_THREAD_FUNC reused_fd_pollcb_poll(apr_thread_t *thd,
                                                    void *data)
{
    struct pollcb_reused_fd *st = data;

    reused_fd_sched(st->cpu, 0);
    while (!st->stop) {
        apr_pollcb_poll(st->pollcb, apr_time_from_msec(10),
                        reused_fd_pollcb_cb, st);
    }
    apr_thread_exit(thd, APR_SUCCESS);
    return NULL;
}

#define REUSED_FD_TRIES 256

/* New sockets until one gets D's descriptor value, U being that one, else
 * the last one, then U is made readable and added.  On Unix the lowest free
 * fd is used first, so the lower free ones are filled first.  The others
 * stay open until the pool is destroyed.
 */
static void reused_fd_open_u(struct pollcb_reused_fd *st)
{
    apr_socket_t *s;
    apr_os_sock_t fd;
    apr_size_t len = 1;
    int k;

    for (k = 0; k < REUSED_FD_TRIES; k++) {
        if (apr_socket_create(&s, APR_INET, SOCK_DGRAM, APR_PROTO_UDP,
                              st->upool) != APR_SUCCESS
            || apr_os_sock_get(&fd, s) != APR_SUCCESS) {
            break;
        }
        st->u = s;
        st->u_fd = fd;
        if (fd == st->d_fd) {
            break;
        }
    }
    apr_sockaddr_info_get(&st->u_sa, "127.0.0.1", APR_INET, 0, 0, st->upool);
    apr_socket_bind(st->u, st->u_sa);
    apr_socket_addr_get(&st->u_sa, APR_LOCAL, st->u);
    apr_socket_sendto(st->sender, st->u_sa, 0, "x", &len);
    st->pfd_u.desc_type = APR_POLL_SOCKET;
    st->pfd_u.desc.s = st->u;
    st->pfd_u.reqevents = APR_POLLIN | (st->rearm ? APR_POLLONESHOT : 0);
    st->u_rv = apr_pollcb_add(st->pollcb, &st->pfd_u);
}

static void * APR_THREAD_FUNC reused_fd_pollcb_add(apr_thread_t *thd,
                                                   void *data)
{
    struct pollcb_reused_fd *st = data;
    apr_interval_time_t deadline = apr_time_monotonic() + apr_time_from_sec(5);

    reused_fd_sched(st->cpu, 0);
    while (!st->u_go && apr_time_monotonic() < deadline) {
        apr_sleep(apr_time_from_msec(1));
    }
    reused_fd_open_u(st);
    st->u_done = 1;
    apr_thread_exit(thd, APR_SUCCESS);
    return NULL;
}

/* D is removed once, by T, or by its callback if T came late */
static void reused_fd_check_removes(abts_case *tc,
                                    const struct pollcb_reused_fd *st,
                                    apr_status_t rv)
{
    if (rv == APR_SUCCESS) {
        ABTS_INT_EQUAL(tc, 1, APR_STATUS_IS_NOTFOUND(st->cb_remove_rv));
    }
    else {
        ABTS_INT_EQUAL(tc, 1, APR_STATUS_IS_NOTFOUND(rv));
        ABTS_INT_EQUAL(tc, APR_SUCCESS, st->cb_remove_rv);
        abts_log_message("the remover came after the callback's remove, "
                         "its wait may not be tested");
    }
}

/* Log when U didn't get D's descriptor value (the collision not produced) */
static void reused_fd_log(const struct pollcb_reused_fd *st)
{
    if (st->u_fd != st->d_fd) {
        abts_log_message("the new socket didn't get the removed one's "
                         "descriptor value, no collision produced");
    }
}

static void pollcb_remove_reused_fd(abts_case *tc, void *data)
{
    struct pollcb_reused_fd st;
    apr_thread_t *poller, *adder;
    apr_status_t rv, retval;
    apr_interval_time_t deadline;
    apr_size_t len = 1;

    memset(&st, 0, sizeof(st));
    st.cpu = -1;
    if (!contract_pollcb_create(tc, &st.pollcb, 4, 0, data)) {
        return;
    }
    rv = apr_pool_create(&st.upool, p);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_socket_create(&st.sender, APR_INET, SOCK_DGRAM, APR_PROTO_UDP,
                           st.upool);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    make_socket_pair(tc, &st.d_rd, &st.d_wr);
    rv = apr_socket_send(st.d_wr, "x", &len);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_os_sock_get(&st.d_fd, st.d_rd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    st.pfd_d.desc_type = APR_POLL_SOCKET;
    st.pfd_d.desc.s = st.d_rd;
    st.pfd_d.reqevents = APR_POLLIN;
    rv = apr_pollcb_add(st.pollcb, &st.pfd_d);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

    rv = apr_thread_create(&adder, NULL, reused_fd_pollcb_add, &st, p);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_thread_create(&poller, NULL, reused_fd_pollcb_poll, &st, p);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    deadline = apr_time_monotonic() + apr_time_from_sec(5);
    while (!st.entered && apr_time_monotonic() < deadline) {
        apr_sleep(apr_time_from_msec(1));
    }
    ABTS_INT_EQUAL(tc, 1, st.entered);
    st.removing = 1;
    rv = apr_pollcb_remove(st.pollcb, &st.pfd_d);
    st.stop = 1;
    apr_thread_join(&retval, poller);
    apr_thread_join(&retval, adder);
    reused_fd_check_removes(tc, &st, rv);

    ABTS_INT_EQUAL(tc, APR_SUCCESS, st.u_rv);
    reused_fd_log(&st);
    /* Called back by the poller already, or now */
    apr_pollcb_poll(st.pollcb, apr_time_from_msec(200), reused_fd_pollcb_cb,
                    &st);
    ABTS_ASSERT(tc, "new descriptor still polled", st.u_calls > 0);

    apr_pollcb_remove(st.pollcb, &st.pfd_u);
    apr_socket_close(st.d_wr);
    apr_pool_destroy(st.upool);
}

/* As above, but D's callback itself opens U, trying to give it D's
 * descriptor value, and adds it after removing and closing D, while T waits
 * in its remove of D.  U is not D added back, so it stays in the pollcb.
 */
static apr_status_t reopen_pollcb_cb(void *baton, apr_pollfd_t *descriptor)
{
    struct pollcb_reused_fd *st = baton;
    apr_interval_time_t deadline = apr_time_monotonic() + apr_time_from_sec(5);

    if (descriptor == &st->pfd_u) {
        char buf[8];
        apr_size_t len = sizeof(buf);

        st->u_calls++;
        apr_socket_recv(st->u, buf, &len);
        return APR_SUCCESS;
    }
    if (st->d_calls++) {
        return APR_SUCCESS;
    }
    st->entered = 1;
    while (!st->removing && apr_time_monotonic() < deadline) {
        apr_sleep(apr_time_from_msec(1));
    }
    apr_sleep(apr_time_from_msec(50)); /* T waits in the remove */
    st->cb_remove_rv = apr_pollcb_remove(st->pollcb, descriptor);
    apr_socket_close(st->d_rd);
    reused_fd_open_u(st);
    return APR_SUCCESS;
}

static void * APR_THREAD_FUNC reopen_pollcb_poll(apr_thread_t *thd,
                                                 void *data)
{
    struct pollcb_reused_fd *st = data;

    while (!st->stop) {
        apr_pollcb_poll(st->pollcb, apr_time_from_msec(10),
                        reopen_pollcb_cb, st);
    }
    apr_thread_exit(thd, APR_SUCCESS);
    return NULL;
}

static void pollcb_remove_reopened_in_cb(abts_case *tc, void *data)
{
    struct pollcb_reused_fd st;
    apr_thread_t *poller;
    apr_status_t rv, retval;
    apr_interval_time_t deadline;
    apr_size_t len = 1;

    memset(&st, 0, sizeof(st));
    st.cpu = -1;
    if (!contract_pollcb_create(tc, &st.pollcb, 4, 0, data)) {
        return;
    }
    rv = apr_pool_create(&st.upool, p);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_socket_create(&st.sender, APR_INET, SOCK_DGRAM, APR_PROTO_UDP,
                           st.upool);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    make_socket_pair(tc, &st.d_rd, &st.d_wr);
    rv = apr_socket_send(st.d_wr, "x", &len);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_os_sock_get(&st.d_fd, st.d_rd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    st.pfd_d.desc_type = APR_POLL_SOCKET;
    st.pfd_d.desc.s = st.d_rd;
    st.pfd_d.reqevents = APR_POLLIN;
    rv = apr_pollcb_add(st.pollcb, &st.pfd_d);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

    rv = apr_thread_create(&poller, NULL, reopen_pollcb_poll, &st, p);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    deadline = apr_time_monotonic() + apr_time_from_sec(5);
    while (!st.entered && apr_time_monotonic() < deadline) {
        apr_sleep(apr_time_from_msec(1));
    }
    ABTS_INT_EQUAL(tc, 1, st.entered);
    st.removing = 1;
    rv = apr_pollcb_remove(st.pollcb, &st.pfd_d);
    st.stop = 1;
    apr_thread_join(&retval, poller);
    reused_fd_check_removes(tc, &st, rv);

    ABTS_INT_EQUAL(tc, APR_SUCCESS, st.u_rv);
    reused_fd_log(&st);
    /* Called back by the poller already, or now */
    apr_pollcb_poll(st.pollcb, apr_time_from_msec(200), reopen_pollcb_cb,
                    &st);
    ABTS_ASSERT(tc, "new descriptor still polled", st.u_calls > 0);
    rv = apr_pollcb_remove(st.pollcb, &st.pfd_u);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

    apr_socket_close(st.d_wr);
    apr_pool_destroy(st.upool);
}

/* As above, with U one-shot, ready once added and re-armed by its callback
 * after a pause.  All the threads run on one CPU, T at the lowest priority.
 * Woken once D's callback returned, T runs only when U's callback pauses.
 * T's remove returns without waiting for U's callback, and U stays in the
 * pollcb.
 */
static void * APR_THREAD_FUNC reused_fd_pollcb_remove(apr_thread_t *thd,
                                                      void *data)
{
    struct pollcb_reused_fd *st = data;
    apr_interval_time_t deadline = apr_time_monotonic() + apr_time_from_sec(5);

    reused_fd_sched(st->cpu, 1);
    while (!st->entered && apr_time_monotonic() < deadline) {
        apr_sleep(apr_time_from_msec(1));
    }
    st->removing = 1;
    st->remove_rv = apr_pollcb_remove(st->pollcb, &st->pfd_d);
    apr_thread_exit(thd, APR_SUCCESS);
    return NULL;
}

static void pollcb_remove_waits_once(abts_case *tc, void *data)
{
    struct pollcb_reused_fd st;
    apr_thread_t *poller, *adder, *remover;
    apr_status_t rv, retval;
    apr_interval_time_t deadline;
    apr_size_t len = 1;
    int calls;

    memset(&st, 0, sizeof(st));
    st.rearm = 1;
    st.cpu = reused_fd_cpu();
    if (!contract_pollcb_create(tc, &st.pollcb, 4, 0, data)) {
        return;
    }
    rv = apr_pool_create(&st.upool, p);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_socket_create(&st.sender, APR_INET, SOCK_DGRAM, APR_PROTO_UDP,
                           st.upool);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    make_socket_pair(tc, &st.d_rd, &st.d_wr);
    rv = apr_socket_send(st.d_wr, "x", &len);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_os_sock_get(&st.d_fd, st.d_rd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    st.pfd_d.desc_type = APR_POLL_SOCKET;
    st.pfd_d.desc.s = st.d_rd;
    st.pfd_d.reqevents = APR_POLLIN;
    rv = apr_pollcb_add(st.pollcb, &st.pfd_d);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

    rv = apr_thread_create(&adder, NULL, reused_fd_pollcb_add, &st, p);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_thread_create(&remover, NULL, reused_fd_pollcb_remove, &st, p);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_thread_create(&poller, NULL, reused_fd_pollcb_poll, &st, p);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    apr_thread_join(&retval, remover);
    apr_thread_join(&retval, adder);
    st.stop = 1;
    apr_thread_join(&retval, poller);

    ABTS_INT_EQUAL(tc, 1, st.entered);
    reused_fd_check_removes(tc, &st, st.remove_rv);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, st.u_rv);
    reused_fd_log(&st);
    /* Still armed (not called back yet, or re-armed by its callback) */
    calls = st.u_calls;
    rv = apr_socket_sendto(st.sender, st.u_sa, 0, "x", &len);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    deadline = apr_time_monotonic() + apr_time_from_sec(1);
    while (st.u_calls == calls && apr_time_monotonic() < deadline) {
        apr_pollcb_poll(st.pollcb, apr_time_from_msec(100),
                        reused_fd_pollcb_cb, &st);
    }
    ABTS_ASSERT(tc, "new descriptor still polled", st.u_calls > calls);

    apr_pollcb_remove(st.pollcb, &st.pfd_u);
    apr_socket_close(st.d_wr);
    apr_pool_destroy(st.upool);
}

/* Pollers of a THREADSAFE pollset (poll and select methods) handle
 * APR_POLLONESHOT UDP sockets.  Each datagram is read, then the socket
 * re-armed and a datagram sent to another idle socket.  Meanwhile the main
 * thread replaces idle sockets (remove, close, new socket, add).  Every
 * return is for a socket with a datagram pending.  None is for a socket
 * idle or being re-armed (an event already consumed) or replaced (the fd of
 * a closed one reused), as a poll of a copy taken before the add would be.
 *
 * The same runs with one thread calling apr_pollset_poll() (THREADSAFE,
 * polling a copy) or apr_pollcb_poll(), finding the descriptors again by
 * their apr_socket_t.  The main thread sends a datagram to the idle socket
 * it replaces, whose new apr_socket_t is allocated at the same address,
 * likely with the same fd.  A return for the new socket with the old one's
 * event is stale.  A return for the old socket found before its remove (its
 * generation, or while being replaced) is not.  Nor is one for an idle
 * socket with a datagram to read, sent to a replaced socket but
 * reaching a new one bound to the same port where the loopback delivers
 * asynchronously (e.g. FreeBSD).  That socket was really readable.
 */
#define STRESS_SLOTS    64
#define STRESS_INFLIGHT 8
#define STRESS_POLLERS  4
#define STRESS_MSECS    500
#define STRESS_REPLACES 5000    /* at most, in STRESS_MSECS */

enum { STRESS_POLLER, STRESS_POLLSET, STRESS_POLLCB };

/* The pollset methods and APIs stressed, one test each */
typedef struct {
    apr_pollset_method_e method;
    int api;
} stress_case_t;

static const stress_case_t stress_cases[] = {
    { APR_POLLSET_POLL, STRESS_POLLER },
    { APR_POLLSET_SELECT, STRESS_POLLER },
    { APR_POLLSET_POLL, STRESS_POLLSET },
    { APR_POLLSET_SELECT, STRESS_POLLSET }
};

enum { STRESS_IDLE, STRESS_PENDING, STRESS_BUSY, STRESS_REPLACING };

struct stress_slot {
    apr_pool_t *pool;
    apr_socket_t *sock;
    apr_sockaddr_t *sa;
    apr_pollfd_t pfd;
    volatile apr_uint32_t state;
    volatile apr_uint32_t gen;      /* incremented by each replacement */
};

struct stress {
    int api;
    apr_pollset_t *pollset;
    apr_pollcb_t *pollcb;
    struct stress_slot slots[STRESS_SLOTS];
    volatile apr_uint32_t stop;
};

struct stress_poller {
    struct stress *st;
    apr_pollset_poller_t *poller;
    apr_socket_t *sender;
    apr_uint32_t seed;
    int valid, stale, raced, stray, errors;
};

static apr_uint32_t stress_rand(apr_uint32_t *seed)
{
    apr_uint32_t x = *seed;

    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return *seed = x;
}

/* The slot's new socket, its client_data the slot's index and generation */
static apr_status_t open_stress_socket(struct stress_slot *s, int k,
                                       apr_pool_t *p)
{
    apr_sockaddr_t *sa;
    apr_status_t rv;

    rv = apr_sockaddr_info_get(&sa, "127.0.0.1", APR_INET, 0, 0, p);
    if (rv == APR_SUCCESS) {
        rv = apr_socket_create(&s->sock, APR_INET, SOCK_DGRAM, APR_PROTO_UDP,
                               p);
    }
    if (rv == APR_SUCCESS) {
        rv = apr_socket_bind(s->sock, sa);
    }
    if (rv == APR_SUCCESS) {
        rv = apr_socket_addr_get(&s->sa, APR_LOCAL, s->sock);
    }
    if (rv == APR_SUCCESS) {
        rv = apr_socket_timeout_set(s->sock, 0);
    }
    if (rv == APR_SUCCESS) {
        apr_uintptr_t gen = apr_atomic_read32(&s->gen);

        memset(&s->pfd, 0, sizeof(s->pfd));
        s->pfd.desc_type = APR_POLL_SOCKET;
        s->pfd.desc.s = s->sock;
        s->pfd.reqevents = APR_POLLIN | APR_POLLONESHOT;
        s->pfd.client_data = (void *)(k | (gen << 8));
    }
    return rv;
}

/* Windows may run out of buffers or ports for a while with sockets closed
 * and opened that fast, so give it some time then.
 */
static apr_status_t stress_socket(struct stress_slot *s, int k)
{
    apr_status_t rv = open_stress_socket(s, k, s->pool);
#ifdef WIN32
    int tries;

    for (tries = 0; rv == APR_FROM_OS_ERROR(WSAENOBUFS) && tries < 100; tries++) {
        apr_pool_clear(s->pool); /* closes the socket, if any */
        apr_sleep(apr_time_from_msec(10));
        rv = open_stress_socket(s, k, s->pool);
    }
#endif
    return rv;
}

static apr_status_t stress_add(struct stress *st, struct stress_slot *s)
{
    if (st->pollcb) {
        return apr_pollcb_add(st->pollcb, &s->pfd);
    }
    return apr_pollset_add(st->pollset, &s->pfd);
}

static apr_status_t stress_remove(struct stress *st, struct stress_slot *s)
{
    if (st->pollcb) {
        return apr_pollcb_remove(st->pollcb, &s->pfd);
    }
    return apr_pollset_remove(st->pollset, &s->pfd);
}

/* Send a datagram to an idle socket (pending then) */
static void stress_send(struct stress *st, apr_socket_t *sender,
                        apr_uint32_t *seed)
{
    while (!st->stop) {
        struct stress_slot *s = &st->slots[stress_rand(seed) % STRESS_SLOTS];

        if (apr_atomic_cas32(&s->state, STRESS_PENDING,
                             STRESS_IDLE) == STRESS_IDLE) {
            apr_size_t len = 1;

            apr_socket_sendto(sender, s->sa, 0, "x", &len);
            return;
        }
    }
}

/* A descriptor returned or called back.  Read its datagram if pending,
 * re-arm it, and send a datagram to another idle socket.
 */
static void stress_handle(struct stress_poller *pt, const apr_pollfd_t *d)
{
    struct stress *st = pt->st;
    apr_uintptr_t v = (apr_uintptr_t)d->client_data;
    struct stress_slot *s = &st->slots[v & 0xFF];
    apr_uint32_t gen = apr_atomic_read32(&s->gen) & 0xFFFFFFu;
    apr_uint32_t state = STRESS_IDLE;
    apr_size_t len;
    char buf[8];

    if (!(d->rtnevents & APR_POLLIN) || (v >> 8) != gen
        || (state = apr_atomic_cas32(&s->state, STRESS_BUSY,
                                     STRESS_PENDING)) != STRESS_PENDING) {
        if (st->api != STRESS_POLLER && (d->rtnevents & APR_POLLIN)
            && ((v >> 8) != gen || state == STRESS_REPLACING)) {
            pt->raced++; /* the old socket, before its remove */
            return;
        }
        /* Not pending.  If idle, read a stray datagram if there is one (the
         * return is valid then), and re-arm it, since this return disarmed it.
         */
        if (apr_atomic_cas32(&s->state, STRESS_BUSY,
                             STRESS_IDLE) == STRESS_IDLE) {
            len = sizeof(buf);
            if (apr_socket_recv(s->sock, buf, &len) == APR_SUCCESS) {
                pt->stray++;
            }
            else {
                pt->stale++;
            }
            if (stress_add(st, s)) {
                pt->errors++;
            }
            apr_atomic_set32(&s->state, STRESS_IDLE);
        }
        else {
            pt->stale++;
        }
        return;
    }
    len = sizeof(buf);
    if (apr_socket_recv(s->sock, buf, &len) || len != 1) {
        pt->stale++; /* nothing to read */
    }
    else {
        pt->valid++;
    }
    if (stress_add(st, s)) {
        pt->errors++;
    }
    apr_atomic_set32(&s->state, STRESS_IDLE);
    stress_send(st, pt->sender, &pt->seed);
}

static apr_status_t stress_pollcb_cb(void *baton, apr_pollfd_t *descriptor)
{
    stress_handle(baton, descriptor);
    return APR_SUCCESS;
}

static void * APR_THREAD_FUNC stress_poll(apr_thread_t *thd, void *data)
{
    struct stress_poller *pt = data;
    struct stress *st = pt->st;
    const apr_pollfd_t *descriptors;
    apr_int32_t num, i;
    apr_status_t rv;

    while (!st->stop) {
        if (st->api == STRESS_POLLCB) {
            rv = apr_pollcb_poll(st->pollcb, apr_time_from_msec(10),
                                 stress_pollcb_cb, pt);
            num = 0;
        }
        else if (st->api == STRESS_POLLSET) {
            rv = apr_pollset_poll(st->pollset, apr_time_from_msec(10),
                                  &num, &descriptors);
        }
        else {
            rv = apr_pollset_poller_poll(pt->poller, apr_time_from_msec(10),
                                         &num, &descriptors);
        }
        if (rv != APR_SUCCESS) {
            if (rv != APR_EINTR && !APR_STATUS_IS_TIMEUP(rv)) {
                pt->errors++;
            }
            continue;
        }
        for (i = 0; i < num; i++) {
            stress_handle(pt, &descriptors[i]);
        }
    }
    apr_thread_exit(thd, APR_SUCCESS);
    return NULL;
}

/* Run the stress with st's pollset or pollcb, created by the caller */
static void stress_run(abts_case *tc, struct stress *st,
                       apr_pollset_method_e m)
{
    struct stress_poller pollers[STRESS_POLLERS];
    apr_thread_t *thds[STRESS_POLLERS];
    apr_socket_t *sender;
    apr_status_t rv, retval;
    apr_uint32_t seed = 88172645u;
    apr_interval_time_t end;
    int i, npollers, valid = 0, stale = 0, raced = 0, stray = 0, errors = 0;
    int replaced = 0;

    npollers = (st->api == STRESS_POLLER) ? STRESS_POLLERS : 1;
    memset(pollers, 0, sizeof(pollers));
    for (i = 0; st->api == STRESS_POLLER && i < npollers; i++) {
        rv = apr_pollset_poller_create(&pollers[i].poller, st->pollset,
                                       STRESS_SLOTS, p);
        if (rv != APR_SUCCESS) {
            ABTS_NOT_IMPL(tc, apr_psprintf(p, "%s: pollers not supported",
                                           apr_poll_method_name(m)));
            apr_pollset_destroy(st->pollset);
            return;
        }
    }

    for (i = 0; i < STRESS_SLOTS; i++) {
        struct stress_slot *s = &st->slots[i];

        apr_pool_create(&s->pool, p);
        rv = stress_socket(s, i);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
        rv = stress_add(st, s);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    }
    rv = apr_socket_create(&sender, APR_INET, SOCK_DGRAM, APR_PROTO_UDP, p);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    for (i = 0; i < npollers; i++) {
        pollers[i].st = st;
        pollers[i].seed = 0x9E3779B9u * (i + 1);
        rv = apr_socket_create(&pollers[i].sender, APR_INET, SOCK_DGRAM,
                               APR_PROTO_UDP, p);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    }
    for (i = 0; i < STRESS_INFLIGHT; i++) {
        stress_send(st, sender, &seed);
    }
    for (i = 0; i < npollers; i++) {
        rv = apr_thread_create(&thds[i], NULL, stress_poll, &pollers[i], p);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    }

    end = apr_time_monotonic() + apr_time_from_msec(STRESS_MSECS);
    while (replaced < STRESS_REPLACES && apr_time_monotonic() < end) {
        struct stress_slot *s = &st->slots[stress_rand(&seed) % STRESS_SLOTS];

        if (apr_atomic_cas32(&s->state, STRESS_REPLACING,
                             STRESS_IDLE) != STRESS_IDLE) {
            continue;
        }
        if (st->api != STRESS_POLLER) {
            apr_size_t len = 1;

            apr_socket_sendto(sender, s->sa, 0, "x", &len);
        }
        rv = stress_remove(st, s);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
        apr_pool_clear(s->pool); /* closes the socket */
        apr_atomic_inc32(&s->gen);
        rv = stress_socket(s, (int)(s - st->slots));
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
        rv = stress_add(st, s);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
        apr_atomic_set32(&s->state, STRESS_IDLE);
        replaced++;
    }
    st->stop = 1;

    for (i = 0; i < npollers; i++) {
        apr_thread_join(&retval, thds[i]);
        valid += pollers[i].valid;
        stale += pollers[i].stale;
        raced += pollers[i].raced;
        stray += pollers[i].stray;
        errors += pollers[i].errors;
        apr_socket_close(pollers[i].sender);
    }
    apr_socket_close(sender);
    if (st->pollset) {
        apr_pollset_destroy(st->pollset);
    }
    for (i = 0; i < STRESS_SLOTS; i++) {
        apr_pool_destroy(st->slots[i].pool);
    }
    ABTS_ASSERT(tc, apr_psprintf(p, "%s %s: %d stale returns (%d valid, %d "
                                 "raced, %d stray, %d replaced)",
                                 apr_poll_method_name(m),
                                 (st->api == STRESS_POLLCB
                                  ? "pollcb"
                                  : (st->api == STRESS_POLLSET
                                     ? "pollset"
                                     : "pollers")),
                                 stale, valid, raced, stray, replaced),
                stale == 0);
    ABTS_INT_EQUAL(tc, 0, errors);
    ABTS_TRUE(tc, valid > 0);
}

static void pollset_threadsafe_stress(abts_case *tc, void *data)
{
    const stress_case_t *c = data;
    struct stress st;

    memset(&st, 0, sizeof(st));
    st.api = c->api;
    if (!oneshot_supported(c->method)
        || apr_pollset_create_ex(&st.pollset, STRESS_SLOTS, p,
                                 APR_POLLSET_THREADSAFE |
                                 (c->api == STRESS_POLLER
                                  ? APR_POLLSET_NOCOPY : 0) |
                                 APR_POLLSET_NODEFAULT,
                                 c->method) != APR_SUCCESS) {
        ABTS_NOT_IMPL(tc, apr_psprintf(p, "%s: THREADSAFE pollset with "
                                       "APR_POLLONESHOT not supported",
                                       apr_poll_method_name(c->method)));
        return;
    }
    stress_run(tc, &st, c->method);
}

static void pollcb_threadsafe_stress(abts_case *tc, void *data)
{
    apr_pollset_method_e m = *(const apr_pollset_method_e *)data;
    struct stress st;

    if (!oneshot_supported(m)) {
        ABTS_NOT_IMPL(tc, apr_psprintf(p, "%s: no APR_POLLONESHOT",
                                       apr_poll_method_name(m)));
        return;
    }
    memset(&st, 0, sizeof(st));
    st.api = STRESS_POLLCB;
    if (!contract_pollcb_create(tc, &st.pollcb, STRESS_SLOTS,
                                APR_POLLSET_THREADSAFE, data)) {
        return;
    }
    stress_run(tc, &st, m);
}
#endif /* APR_HAS_THREADS */

static void poller_method(abts_case *tc, apr_pollset_method_e m,
                          int use_pipe, int *n)
{
    apr_status_t rv;
    apr_pollset_t *pollset;
    apr_pollset_poller_t *poller;
    apr_pollfd_t pfd;
    readable_t r;
    apr_int32_t num;
    const apr_pollfd_t *descriptors;

    rv = apr_pollset_create_ex(&pollset, 2, p,
                               APR_POLLSET_WAKEABLE | APR_POLLSET_NOCOPY |
                               APR_POLLSET_NODEFAULT, m);
    if (rv != APR_SUCCESS) {
        return;
    }
    rv = apr_pollset_poller_create(&poller, pollset, 4, p);
    if (rv == APR_ENOTIMPL) {
        apr_pollset_destroy(pollset);
        return;
    }
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ++*n;

    /* At least one result */
    rv = apr_pollset_poller_create(&poller, pollset, 0, p);
    ABTS_INT_EQUAL(tc, APR_EINVAL, rv);
    rv = apr_pollset_poller_create(&poller, pollset, 4, p);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

    /* Nothing signalled */
    num = -1;
    rv = apr_pollset_poller_poll(poller, 0, &num, &descriptors);
    ABTS_INT_EQUAL(tc, APR_TIMEUP, rv);
    ABTS_INT_EQUAL(tc, 0, num);

    /* The wakeup alone interrupts it (APR_EINTR), once (drained) */
    rv = apr_pollset_wakeup(pollset);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_pollset_poller_poll(poller, -1, &num, &descriptors);
    ABTS_INT_EQUAL(tc, APR_EINTR, rv);
    ABTS_INT_EQUAL(tc, 0, num);
    rv = apr_pollset_poller_poll(poller, 0, &num, &descriptors);
    ABTS_INT_EQUAL(tc, APR_TIMEUP, rv);
    rv = apr_pollset_poll(pollset, 0, &num, &descriptors);
    ABTS_INT_EQUAL(tc, APR_TIMEUP, rv);

    /* A signalled descriptor is returned in the poller's array */
    make_readable(tc, &r, &pfd, use_pipe);
    pfd.reqevents = APR_POLLIN;
    pfd.client_data = &r;
    rv = apr_pollset_add(pollset, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

    rv = apr_pollset_poller_poll(poller, apr_time_from_sec(1), &num,
                                 &descriptors);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 1, num);
    ABTS_INT_EQUAL(tc, pfd.desc_type, descriptors[0].desc_type);
    ABTS_PTR_EQUAL(tc, &r, descriptors[0].client_data);
    ABTS_ASSERT(tc, "POLLIN", descriptors[0].rtnevents & APR_POLLIN);

    close_readable(&r);
    apr_pollset_destroy(pollset);

    /* Not supported without APR_POLLSET_NOCOPY */
    rv = apr_pollset_create_ex(&pollset, 1, p, APR_POLLSET_NODEFAULT, m);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_pollset_poller_create(&poller, pollset, 4, p);
    ABTS_INT_EQUAL(tc, APR_ENOTIMPL, rv);
    rv = apr_pollset_poller_create(&poller, pollset, 0, p);
    ABTS_INT_EQUAL(tc, APR_EINVAL, rv);
    apr_pollset_destroy(pollset);
}

static void pollset_poller(abts_case *tc, void *data)
{
    int i, n = 0;

    for (i = 0; i < NUM_POLLSET_METHODS; i++) {
        poller_method(tc, pollset_methods[i], 0, &n);
#if APR_FILES_AS_SOCKETS
        poller_method(tc, pollset_methods[i], 1, &n);
#endif
    }
    if (!n) {
        ABTS_NOT_IMPL(tc, "pollset pollers not supported by any method here");
    }
}

/* A one-shot descriptor returned (disarmed) by a poller is not returned
 * again by a poller's next poll returning another descriptor
 */
static void poller_disarmed_method(abts_case *tc, apr_pollset_method_e m,
                                   int *n)
{
    apr_status_t rv;
    apr_pollset_t *pollset;
    apr_pollset_poller_t *poller;
    apr_pollfd_t pfds[2];
    readable_t r[2];
    apr_int32_t num;
    const apr_pollfd_t *descriptors;
    int i;

    if (!oneshot_supported(m)) {
        return;
    }
    rv = apr_pollset_create_ex(&pollset, 2, p,
                               APR_POLLSET_NOCOPY | APR_POLLSET_NODEFAULT, m);
    if (rv != APR_SUCCESS) {
        return;
    }
    rv = apr_pollset_poller_create(&poller, pollset, 4, p);
    if (rv != APR_SUCCESS) {
        apr_pollset_destroy(pollset);
        return;
    }
    ++*n;

    for (i = 0; i < 2; i++) {
        make_readable(tc, &r[i], &pfds[i], 0);
        pfds[i].reqevents = APR_POLLIN | APR_POLLONESHOT;
        pfds[i].client_data = &r[i];
    }
    rv = apr_pollset_add(pollset, &pfds[0]);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_pollset_poller_poll(poller, apr_time_from_sec(1), &num,
                                 &descriptors);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 1, num);
    ABTS_PTR_EQUAL(tc, &r[0], descriptors[0].client_data);

    /* The first one is disarmed (still readable), the second one ready */
    rv = apr_pollset_add(pollset, &pfds[1]);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_pollset_poller_poll(poller, apr_time_from_sec(1), &num,
                                 &descriptors);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 1, num);
    ABTS_PTR_EQUAL(tc, &r[1], descriptors[0].client_data);

    for (i = 0; i < 2; i++) {
        close_readable(&r[i]);
    }
    apr_pollset_destroy(pollset);
}

static void pollset_poller_disarmed(abts_case *tc, void *data)
{
    int i, n = 0;

    for (i = 0; i < NUM_POLLSET_METHODS; i++) {
        poller_disarmed_method(tc, pollset_methods[i], &n);
    }
    if (!n) {
        ABTS_NOT_IMPL(tc, "one-shot pollset pollers not supported by any method here");
    }
}

/* A one-shot descriptor polled for APR_POLLIN and APR_POLLOUT is returned
 * readable while not writable (its send buffer full), then removed.  It is
 * not returned once writable.  kqueue deletes both filters, also where the
 * returned one is deleted already (EV_ONESHOT where EV_DISPATCH is missing).
 * If the send buffer drained before the poll anyway, it may be returned
 * writable too, which is logged.
 */
static void oneshot_remove_both_method(abts_case *tc, apr_pollset_method_e m,
                                       int *n)
{
    apr_status_t rv;
    apr_pollset_t *pollset;
    apr_pollfd_t pfd, wpfd;
    readable_t r;
    apr_int32_t num;
    const apr_pollfd_t *descriptors;
    char buf[8192];
    apr_size_t len;
    int i;

    if (!oneshot_supported(m)) {
        return;
    }
    rv = apr_pollset_create_ex(&pollset, 1, p, APR_POLLSET_NODEFAULT, m);
    if (rv != APR_SUCCESS) {
        return;
    }
    ++*n;

    make_readable(tc, &r, &pfd, 0);
    memset(buf, 'x', sizeof(buf));
    rv = apr_socket_opt_set(r.srd, APR_SO_NONBLOCK, 1);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_socket_opt_set(r.swr, APR_SO_NONBLOCK, 1);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    /* Fill the send buffer and the peer's receive buffer, sized so that they
     * don't grow, until not writable once the data in flight settled.
     */
    apr_socket_opt_set(r.srd, APR_SO_SNDBUF, 8192);
    apr_socket_opt_set(r.swr, APR_SO_RCVBUF, 8192);
    wpfd = pfd;
    wpfd.reqevents = APR_POLLOUT;
    for (i = 0; i < 100; i++) {
        do {
            len = sizeof(buf);
            rv = apr_socket_send(r.srd, buf, &len);
        } while (rv == APR_SUCCESS);
        ABTS_INT_EQUAL(tc, 1, APR_STATUS_IS_EAGAIN(rv));
        if (apr_poll(&wpfd, 1, &num, apr_time_from_msec(50)) == APR_TIMEUP) {
            break;
        }
    }
    ABTS_ASSERT(tc, "not writable", i < 100);

    pfd.reqevents = APR_POLLIN | APR_POLLOUT | APR_POLLONESHOT;
    pfd.client_data = &r;
    rv = apr_pollset_add(pollset, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    rv = apr_pollset_poll(pollset, apr_time_from_sec(1), &num, &descriptors);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    /* Two results with kqueue, one per filter */
    ABTS_ASSERT(tc, "returned", num == 1 || num == 2);
    ABTS_ASSERT(tc, "readable", descriptors[0].rtnevents & APR_POLLIN
                                || (num == 2
                                    && descriptors[1].rtnevents & APR_POLLIN));
    if (num != 1 || descriptors[0].rtnevents != APR_POLLIN) {
        abts_log_message("%s: writable before the poll, the remove of an "
                         "armed APR_POLLOUT not tested",
                         apr_poll_method_name(m));
    }

    apr_pollset_remove(pollset, &pfd);

    /* Writable once the peer read everything (sent as it reads) */
    for (i = 0; i < 100; i++) {
        do {
            len = sizeof(buf);
            rv = apr_socket_recv(r.swr, buf, &len);
        } while (rv == APR_SUCCESS);
        ABTS_INT_EQUAL(tc, 1, APR_STATUS_IS_EAGAIN(rv));
        if (apr_poll(&wpfd, 1, &num, apr_time_from_msec(10)) == APR_SUCCESS) {
            break;
        }
    }
    ABTS_ASSERT(tc, "writable", i < 100);

    num = -1;
    rv = apr_pollset_poll(pollset, apr_time_from_msec(100), &num,
                          &descriptors);
    ABTS_INT_EQUAL(tc, APR_TIMEUP, rv);
    ABTS_INT_EQUAL(tc, 0, num);

    close_readable(&r);
    apr_pollset_destroy(pollset);
}

static void pollset_oneshot_remove_both(abts_case *tc, void *data)
{
    int i, n = 0;

    for (i = 0; i < NUM_POLLSET_METHODS; i++) {
        oneshot_remove_both_method(tc, pollset_methods[i], &n);
    }
    if (!n) {
        ABTS_NOT_IMPL(tc, "APR_POLLONESHOT not supported by any method's pollset here");
    }
}

/* Stores the events of the descriptor returned by apr_pollcb_poll() */
static apr_status_t rdhup_pollcb_cb(void *baton, apr_pollfd_t *descriptor)
{
    *(apr_int16_t *)baton = descriptor->rtnevents;
    return APR_SUCCESS;
}

/* Polls srv for up to 100ms with the pollset or else the pollcb, returns its
 * events, -1 if not returned.
 */
static apr_int16_t rdhup_poll(abts_case *tc, apr_pollset_t *ps,
                              apr_pollcb_t *pcb)
{
    apr_status_t rv;
    apr_int16_t rtnevents = -1;

    if (ps) {
        apr_int32_t num = 0;
        const apr_pollfd_t *descriptors;

        rv = apr_pollset_poll(ps, apr_time_from_msec(100), &num, &descriptors);
        if (rv == APR_SUCCESS) {
            ABTS_INT_EQUAL(tc, 1, num);
            rtnevents = descriptors[0].rtnevents;
        }
    }
    else {
        rv = apr_pollcb_poll(pcb, apr_time_from_msec(100), rdhup_pollcb_cb,
                             &rtnevents);
    }
    ABTS_ASSERT(tc, "poll", rv == APR_SUCCESS || APR_STATUS_IS_TIMEUP(rv));
    return rtnevents;
}

/* APR_POLLRDHUP on the method m, with a pollset (pollcb == 0) or a pollcb,
 * edge-triggered or not: the server's socket is returned readable without
 * APR_POLLRDHUP after the client's data, and readable with APR_POLLRDHUP
 * after the client shut down its writing side (edge-triggered: as a new
 * condition, the data being still unread). Methods not supporting it fail
 * to add with APR_ENOTIMPL (skipped).
 */
static void rdhup_method(abts_case *tc, apr_pollset_method_e m, int pollcb,
                         int edge, int *n)
{
    apr_status_t rv;
    apr_pollset_t *ps = NULL;
    apr_pollcb_t *pcb = NULL;
    apr_pollfd_t pfd;
    apr_socket_t *cli, *srv;
    apr_size_t len = 1;
    apr_int16_t ev;
    char buf[2];

    if (pollcb) {
        rv = apr_pollcb_create_ex(&pcb, 1, p, APR_POLLSET_NODEFAULT, m);
    }
    else {
        rv = apr_pollset_create_ex(&ps, 1, p,
                                   APR_POLLSET_NOCOPY | APR_POLLSET_NODEFAULT,
                                   m);
    }
    if (rv != APR_SUCCESS) {
        return;
    }
    make_socket_pair(tc, &srv, &cli);

    pfd.desc_type = APR_POLL_SOCKET;
    pfd.desc.s = srv;
    pfd.client_data = srv;
    pfd.reqevents = APR_POLLIN | APR_POLLRDHUP | (edge ? APR_POLLET : 0);
    rv = pollcb ? apr_pollcb_add(pcb, &pfd) : apr_pollset_add(ps, &pfd);
    if (rv == APR_ENOTIMPL) {
        goto cleanup;
    }
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ++*n;

    /* Data only */
    rv = apr_socket_send(cli, "x", &len);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ev = rdhup_poll(tc, ps, pcb);
    ABTS_ASSERT(tc, "readable after the data", ev != -1 && (ev & APR_POLLIN));
    ABTS_ASSERT(tc, "no RDHUP before the shutdown",
                ev == -1 || !(ev & APR_POLLRDHUP));
    if (edge) {
        /* Not returned again while still readable */
        ev = rdhup_poll(tc, ps, pcb);
        ABTS_INT_EQUAL(tc, -1, ev);
    }

    /* Then the client's half-close, the data still unread */
    rv = apr_socket_shutdown(cli, APR_SHUTDOWN_WRITE);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ev = rdhup_poll(tc, ps, pcb);
    if (!edge) {
        /* Level-triggered, still readable for the data: returned at once,
         * maybe before the shutdown arrived (kqueue), so poll again a
         * while for it
         */
        int i;
        for (i = 0; i < 100 && ev != -1 && !(ev & APR_POLLRDHUP); i++) {
            apr_sleep(apr_time_from_msec(10));
            ev = rdhup_poll(tc, ps, pcb);
        }
    }
    ABTS_ASSERT(tc, "readable after the shutdown",
                ev != -1 && (ev & APR_POLLIN));
    ABTS_ASSERT(tc, "RDHUP after the shutdown",
                ev != -1 && (ev & APR_POLLRDHUP));

    /* The data, then the end of file */
    len = sizeof(buf);
    rv = apr_socket_recv(srv, buf, &len);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_SIZE_EQUAL(tc, 1, len);
    len = sizeof(buf);
    rv = apr_socket_recv(srv, buf, &len);
    ABTS_INT_EQUAL(tc, APR_EOF, rv);

    rv = pollcb ? apr_pollcb_remove(pcb, &pfd) : apr_pollset_remove(ps, &pfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
cleanup:
    apr_socket_close(cli);
    apr_socket_close(srv);
    if (ps) {
        apr_pollset_destroy(ps);
    }
}

static void pollset_rdhup(abts_case *tc, void *data)
{
    int i, n = 0;

    for (i = 0; i < NUM_POLLSET_METHODS; i++) {
        rdhup_method(tc, pollset_methods[i], 0, 0, &n);
        rdhup_method(tc, pollset_methods[i], 0, 1, &n);
    }
    if (!n) {
        ABTS_NOT_IMPL(tc, "APR_POLLRDHUP not supported by any method's pollset here");
    }
}

static void pollcb_rdhup(abts_case *tc, void *data)
{
    int i, n = 0;

    for (i = 0; i < NUM_POLLSET_METHODS; i++) {
        rdhup_method(tc, pollset_methods[i], 1, 0, &n);
        rdhup_method(tc, pollset_methods[i], 1, 1, &n);
    }
    if (!n) {
        ABTS_NOT_IMPL(tc, "APR_POLLRDHUP not supported by any method's pollcb here");
    }
}

/* APR_POLLRDHUP with apr_poll(), where its method honors it (skipped
 * otherwise): the server's socket is returned readable without APR_POLLRDHUP
 * after the client's data, and with it after the client shut down its writing
 * side.
 */
static void poll_rdhup(abts_case *tc, void *data)
{
    apr_status_t rv;
    apr_pollfd_t pfd;
    apr_socket_t *cli, *srv;
    apr_size_t len = 1;
    apr_int32_t num;
    int i;

    if (!(apr_poll_method_options(apr_poll_method_get()) & APR_POLLRDHUP)) {
        ABTS_NOT_IMPL(tc, apr_psprintf(p, "%s: no APR_POLLRDHUP for apr_poll()",
                                       apr_poll_method_name(apr_poll_method_get())));
        return;
    }
    make_socket_pair(tc, &srv, &cli);

    pfd.desc_type = APR_POLL_SOCKET;
    pfd.desc.s = srv;
    pfd.client_data = srv;
    pfd.reqevents = APR_POLLIN | APR_POLLRDHUP;
    pfd.rtnevents = 0;
    num = 0;
    rv = apr_poll(&pfd, 1, &num, 0);
    ABTS_ASSERT(tc, "poll", rv == APR_SUCCESS || APR_STATUS_IS_TIMEUP(rv));
    ABTS_INT_EQUAL(tc, 0, num);

    /* Data only */
    rv = apr_socket_send(cli, "x", &len);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    pfd.rtnevents = 0;
    rv = apr_poll(&pfd, 1, &num, apr_time_from_msec(100));
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    ABTS_INT_EQUAL(tc, 1, num);
    ABTS_ASSERT(tc, "readable after the data", pfd.rtnevents & APR_POLLIN);
    ABTS_ASSERT(tc, "no RDHUP before the shutdown",
                !(pfd.rtnevents & APR_POLLRDHUP));

    /* Then the client's half-close, the data still unread: readable at once
     * for the data, maybe before the shutdown arrived, so poll again a while
     */
    rv = apr_socket_shutdown(cli, APR_SHUTDOWN_WRITE);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    for (i = 0; i < 100; i++) {
        pfd.rtnevents = 0;
        rv = apr_poll(&pfd, 1, &num, apr_time_from_msec(100));
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
        if (pfd.rtnevents & APR_POLLRDHUP) {
            break;
        }
        apr_sleep(apr_time_from_msec(10));
    }
    ABTS_ASSERT(tc, "readable after the shutdown", pfd.rtnevents & APR_POLLIN);
    ABTS_ASSERT(tc, "RDHUP after the shutdown",
                pfd.rtnevents & APR_POLLRDHUP);

    apr_socket_close(cli);
    apr_socket_close(srv);
}

#if APR_HAS_THREADS
/* One poll of the pollset or the pollcb for up to 5 s: its status, what it
 * returned or called back, how long it took
 */
struct implicit_wakeup_poller {
    apr_pollset_t *pollset;
    apr_pollcb_t *pollcb;
    apr_status_t rv;
    apr_int32_t num;
    const apr_pollfd_t *descriptors;
    int calls;
    apr_interval_time_t elapsed;
};

static void * APR_THREAD_FUNC implicit_wakeup_poll(apr_thread_t *thd,
                                                   void *data)
{
    struct implicit_wakeup_poller *poller = data;
    apr_interval_time_t start = apr_time_monotonic();

    if (poller->pollset) {
        poller->rv = apr_pollset_poll(poller->pollset, apr_time_from_sec(5),
                                      &poller->num, &poller->descriptors);
    }
    else {
        poller->rv = apr_pollcb_poll(poller->pollcb, apr_time_from_sec(5),
                                     count_pollcb_cb, &poller->calls);
    }
    poller->elapsed = apr_time_monotonic() - start;
    apr_thread_exit(thd, APR_SUCCESS);
    return NULL;
}

/* A descriptor added (ready) to a THREADSAFE pollset or to a pollcb of
 * method m while another thread polls it is returned or called back by that
 * poll, well before its timeout.  This holds with the poll and select
 * methods too, which poll a copy of the set and are woken up by the add.
 * With APR_POLLSET_WAKEABLE (wakeable), they return APR_EINTR instead.
 * Without it, apr_pollset_wakeup() and apr_pollcb_wakeup() return APR_EINIT.
 */
static void implicit_wakeup_method(abts_case *tc, apr_pollset_method_e m,
                                   int use_pollcb, int wakeable, int *n)
{
    apr_uint32_t flags = APR_POLLSET_NODEFAULT;
    const char *name = apr_poll_method_name(m);
    struct implicit_wakeup_poller poller;
    apr_status_t rv, retval;
    apr_thread_t *thd;
    apr_pollfd_t pfd;
    readable_t r;
    int interrupted, returned;

    if (wakeable) {
        flags |= APR_POLLSET_WAKEABLE;
    }
    memset(&poller, 0, sizeof(poller));
    if (use_pollcb) {
        rv = apr_pollcb_create_ex(&poller.pollcb, 2, p, flags, m);
    }
    else {
        rv = apr_pollset_create_ex(&poller.pollset, 2, p,
                                   flags | APR_POLLSET_THREADSAFE, m);
    }
    if (rv != APR_SUCCESS) {
        return;
    }
    ++*n;

    make_readable(tc, &r, &pfd, 0);
    pfd.reqevents = APR_POLLIN;

    rv = apr_thread_create(&thd, NULL, implicit_wakeup_poll, &poller, p);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    apr_sleep(apr_time_from_msec(20)); /* let it poll */

    /* Added while the other thread polls */
    if (use_pollcb) {
        rv = apr_pollcb_add(poller.pollcb, &pfd);
    }
    else {
        rv = apr_pollset_add(poller.pollset, &pfd);
    }
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

    apr_thread_join(&retval, thd);
    if (use_pollcb) {
        returned = (poller.rv == APR_SUCCESS && poller.calls == 1);
    }
    else {
        returned = (poller.rv == APR_SUCCESS && poller.num == 1
                    && poller.descriptors[0].desc.s == pfd.desc.s);
    }
    interrupted = (wakeable
                   && (m == APR_POLLSET_POLL || m == APR_POLLSET_SELECT));
    if (interrupted) {
        /* The add may come before the poll starts.  The descriptor is
         * returned (or called back) then.
         */
        ABTS_ASSERT(tc, apr_psprintf(p, "%s: poll interrupted by the add, "
                                     "or the descriptor returned", name),
                    poller.rv == APR_EINTR || returned);
    }
    else if (use_pollcb) {
        ABTS_ASSERT(tc, apr_psprintf(p, "%s: added descriptor called back",
                                     name),
                    returned);
    }
    else {
        ABTS_ASSERT(tc, apr_psprintf(p, "%s: added descriptor returned",
                                     name),
                    returned);
    }
    ABTS_ASSERT(tc, apr_psprintf(p, "%s: poll returned before its timeout",
                                 name),
                poller.elapsed < apr_time_from_sec(2));

    if (use_pollcb) {
        if (!wakeable) {
            rv = apr_pollcb_wakeup(poller.pollcb);
            ABTS_INT_EQUAL(tc, APR_EINIT, rv);
        }
        rv = apr_pollcb_remove(poller.pollcb, &pfd);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    }
    else {
        if (!wakeable) {
            rv = apr_pollset_wakeup(poller.pollset);
            ABTS_INT_EQUAL(tc, APR_EINIT, rv);
        }
        rv = apr_pollset_remove(poller.pollset, &pfd);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
        apr_pollset_destroy(poller.pollset);
    }
    close_readable(&r);
}

static void poll_implicit_wakeup(abts_case *tc, void *data)
{
    int i, n = 0;

    for (i = 0; i < NUM_POLLSET_METHODS; i++) {
        implicit_wakeup_method(tc, pollset_methods[i], 0, 0, &n);
        implicit_wakeup_method(tc, pollset_methods[i], 1, 0, &n);
        implicit_wakeup_method(tc, pollset_methods[i], 0, 1, &n);
        implicit_wakeup_method(tc, pollset_methods[i], 1, 1, &n);
    }
    if (!n) {
        ABTS_NOT_IMPL(tc, "APR_POLLSET_THREADSAFE not supported by any method here");
    }
}
#endif

#define JUSTSLEEP_DELAY apr_time_from_msec(200)
#if HAVE_EPOLL_WAIT_RELIABLE_TIMEOUT
#define JUSTSLEEP_ENOUGH(ts, te) \
    ((te) - (ts) >= JUSTSLEEP_DELAY)
#else
#define JUSTSLEEP_JIFFY apr_time_from_msec(10)
#define JUSTSLEEP_ENOUGH(ts, te) \
    ((te) - (ts) >= JUSTSLEEP_DELAY - JUSTSLEEP_JIFFY)
#endif

static void justsleep(abts_case *tc, void *data)
{
    apr_int32_t nsds;
    const apr_pollfd_t *hot_files;
    apr_pollset_t *pollset;
    apr_status_t rv;
    apr_interval_time_t t1, t2;
    int i;
    apr_pollset_method_e methods[] = {
        APR_POLLSET_DEFAULT,
        APR_POLLSET_SELECT,
        APR_POLLSET_KQUEUE,
        APR_POLLSET_PORT,
        APR_POLLSET_EPOLL,
        APR_POLLSET_POLL,
        APR_POLLSET_AFD};

    nsds = 1;
    t1 = apr_time_monotonic();
    rv = apr_poll(NULL, 0, &nsds, JUSTSLEEP_DELAY);
    t2 = apr_time_monotonic();
    ABTS_INT_EQUAL(tc, 1, APR_STATUS_IS_TIMEUP(rv));
    ABTS_INT_EQUAL(tc, 0, nsds);
    ABTS_ASSERT(tc,
                "apr_poll() didn't sleep",
                JUSTSLEEP_ENOUGH(t1, t2));

    for (i = 0; i < sizeof methods / sizeof methods[0]; i++) {
        rv = apr_pollset_create_ex(&pollset, 5, p, 0, methods[i]);
        if (rv != APR_ENOTIMPL) {
            ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

            nsds = 1;
            t1 = apr_time_monotonic();
            rv = apr_pollset_poll(pollset, JUSTSLEEP_DELAY, &nsds, &hot_files);
            t2 = apr_time_monotonic();
            ABTS_INT_EQUAL(tc, 1, APR_STATUS_IS_TIMEUP(rv));
            ABTS_INT_EQUAL(tc, 0, nsds);
            ABTS_ASSERT(tc,
                        "apr_pollset_poll() didn't sleep",
                        JUSTSLEEP_ENOUGH(t1, t2));

            rv = apr_pollset_destroy(pollset);
            ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
        }

        rv = apr_pollcb_create_ex(&pollcb, 5, p, 0, methods[i]);
        if (rv != APR_ENOTIMPL) {
            ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

            t1 = apr_time_monotonic();
            rv = apr_pollcb_poll(pollcb, JUSTSLEEP_DELAY, NULL, NULL);
            t2 = apr_time_monotonic();
            ABTS_INT_EQUAL(tc, 1, APR_STATUS_IS_TIMEUP(rv));
            ABTS_ASSERT(tc,
                        "apr_pollcb_poll() didn't sleep",
                        JUSTSLEEP_ENOUGH(t1, t2));

            /* no apr_pollcb_destroy() */
        }
    }
}

#ifdef WIN32
/* The tests using default_pollset_impl run again with the AFD method */
static void use_afd(abts_case *tc, void *data)
{
    default_pollset_impl = APR_POLLSET_AFD;
}

static void use_default(abts_case *tc, void *data)
{
    default_pollset_impl = APR_POLLSET_DEFAULT;
}
#endif

/* The tests of a pollset and a pollcb of default_pollset_impl, with the
 * sockets created
 */
static void run_impl_tests(abts_suite *suite)
{
    abts_run_test(suite, setup_pollset, NULL);
    abts_run_test(suite, multi_event_pollset, NULL);
    abts_run_test(suite, add_sockets_pollset, NULL);
    abts_run_test(suite, nomessage_pollset, NULL);
    abts_run_test(suite, send0_pollset, NULL);
    abts_run_test(suite, recv0_pollset, NULL);
    abts_run_test(suite, send_middle_pollset, NULL);
    abts_run_test(suite, clear_middle_pollset, NULL);
    abts_run_test(suite, send_last_pollset, NULL);
    abts_run_test(suite, clear_last_pollset, NULL);
    abts_run_test(suite, pollset_remove, NULL);
    abts_run_test(suite, close_all_sockets, NULL);
    abts_run_test(suite, create_all_sockets, NULL);
    abts_run_test(suite, setup_pollcb, NULL);
    abts_run_test(suite, trigger_pollcb, NULL);
    abts_run_test(suite, timeout_pollcb, NULL);
    abts_run_test(suite, timeout_pollin_pollcb, NULL);
    abts_run_test(suite, pollcb_methods, NULL);
    abts_run_test(suite, pollset_wakeup, NULL);
    abts_run_test(suite, pollcb_wakeup, NULL);
}

#if APR_HAS_THREADS
#define NUM_POLLERS 8

/* A poller thread counting the descriptors returned, by their client_data
 * (an apr_uint32_t), until done
 */
typedef struct {
    apr_pollset_poller_t *poller;
    apr_thread_t *thd;
    volatile apr_uint32_t *done;
    apr_status_t failed;
} counting_poller_t;

static void * APR_THREAD_FUNC counting_poll(apr_thread_t *thd, void *data)
{
    counting_poller_t *cp = data;
    const apr_pollfd_t *descriptors;
    apr_int32_t num, i;
    apr_status_t rv;

    while (!apr_atomic_read32(cp->done)) {
        rv = apr_pollset_poller_poll(cp->poller, apr_time_from_msec(20), &num,
                                     &descriptors);
        if (rv == APR_SUCCESS) {
            for (i = 0; i < num; i++) {
                apr_atomic_inc32(descriptors[i].client_data);
            }
        }
        else if (!APR_STATUS_IS_TIMEUP(rv) && !APR_STATUS_IS_EINTR(rv)) {
            cp->failed = rv;
        }
    }
    apr_thread_exit(thd, APR_SUCCESS);
    return NULL;
}

/* Start NUM_POLLERS counting pollers on pollset, return 0 if it has none */
static int start_pollers(abts_case *tc, apr_pollset_t *pollset,
                         counting_poller_t *cps, volatile apr_uint32_t *done)
{
    apr_status_t rv;
    int i;

    *done = 0;
    for (i = 0; i < NUM_POLLERS; i++) {
        rv = apr_pollset_poller_create(&cps[i].poller, pollset, 4, p);
        if (rv == APR_ENOTIMPL) {
            return 0;
        }
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
        cps[i].done = done;
        cps[i].failed = APR_SUCCESS;
    }
    for (i = 0; i < NUM_POLLERS; i++) {
        rv = apr_thread_create(&cps[i].thd, NULL, counting_poll, &cps[i], p);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    }
    apr_sleep(apr_time_from_msec(20)); /* let them poll */
    return 1;
}

static void stop_pollers(abts_case *tc, counting_poller_t *cps,
                         volatile apr_uint32_t *done)
{
    apr_status_t retval;
    int i;

    apr_atomic_set32(done, 1);
    for (i = 0; i < NUM_POLLERS; i++) {
        apr_thread_join(&retval, cps[i].thd);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, cps[i].failed);
    }
}

/* Until *count is not zero or the deadline */
static void wait_counted(volatile apr_uint32_t *count,
                         apr_interval_time_t deadline)
{
    while (!apr_atomic_read32(count) && apr_time_monotonic() < deadline) {
        apr_sleep(apr_time_from_msec(1));
    }
}

#define NUM_REARMS 10000
#define REARM_SPIN_MAX 30000

/* A readable one-shot descriptor is removed and added again, each time with
 * another apr_pollfd_t, while several pollers poll its pollset.  Each of its
 * registrations is returned once at most, none with the apr_pollfd_t of a
 * later one (e.g. a notification dequeued before the removal and handled
 * after it), and the last one is returned.  A random spin after each add
 * lets the pollers dequeue a notification at any point of the next removal
 * and add.
 */
static void poller_readd_method(abts_case *tc, apr_pollset_method_e m,
                                int *n)
{
    apr_status_t rv;
    apr_pollset_t *pollset;
    counting_poller_t cps[NUM_POLLERS];
    volatile apr_uint32_t done;
    apr_pollfd_t pfd, *pfds;
    apr_uint32_t *counts;
    readable_t r;
    volatile int spin;
    int i;

    if (!oneshot_supported(m)) {
        return;
    }
    rv = apr_pollset_create_ex(&pollset, 2, p,
                               APR_POLLSET_THREADSAFE | APR_POLLSET_NOCOPY |
                               APR_POLLSET_NODEFAULT, m);
    if (rv != APR_SUCCESS) {
        return;
    }
    if (!start_pollers(tc, pollset, cps, &done)) {
        apr_pollset_destroy(pollset);
        return;
    }
    ++*n;

    make_readable(tc, &r, &pfd, 0);
    wait_readable(tc, &r);
    pfd.reqevents = APR_POLLIN | APR_POLLONESHOT;
    pfds = apr_pcalloc(p, NUM_REARMS * sizeof(*pfds));
    counts = apr_pcalloc(p, NUM_REARMS * sizeof(*counts));
    for (i = 0; i < NUM_REARMS; i++) {
        pfds[i] = pfd;
        pfds[i].client_data = &counts[i];
        if (i) {
            rv = apr_pollset_remove(pollset, &pfds[i - 1]);
            ABTS_ASSERT(tc, "remove",
                        rv == APR_SUCCESS || APR_STATUS_IS_NOTFOUND(rv));
        }
        rv = apr_pollset_add(pollset, &pfds[i]);
        ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
        for (spin = rand() % REARM_SPIN_MAX; spin > 0; spin--) {
        }
        if (i % 8 == 7) {
            /* Let the pollers dequeue sometimes */
            apr_thread_yield();
        }
    }
    wait_counted(&counts[NUM_REARMS - 1],
                 apr_time_monotonic() + apr_time_from_sec(2));
    apr_sleep(apr_time_from_msec(100));
    stop_pollers(tc, cps, &done);

    for (i = 0; i < NUM_REARMS; i++) {
        ABTS_ASSERT(tc, "returned once at most", counts[i] <= 1);
    }
    ABTS_INT_EQUAL(tc, 1, counts[NUM_REARMS - 1]);

    close_readable(&r);
    apr_pollset_destroy(pollset);
}

static void pollset_poller_readd(abts_case *tc, void *data)
{
    int i, n = 0;

    for (i = 0; i < NUM_POLLSET_METHODS; i++) {
        poller_readd_method(tc, pollset_methods[i], &n);
    }
    if (!n) {
        ABTS_NOT_IMPL(tc, "pollset pollers with APR_POLLONESHOT not supported by any method here");
    }
}
#endif /* APR_HAS_THREADS */

#ifdef TEST_KQUEUE_FD
/* An add for APR_POLLIN and APR_POLLOUT of a kqueue fd, which has a read
 * filter but no write filter, fails with kqueue.  The read filter it added
 * must not stay: nothing is returned, by the pollset nor by the pollcb, and
 * the pollset doesn't return the next descriptor added with the stale
 * filter's events.
 */
static void kqueue_failed_add(abts_case *tc, void *data)
{
    apr_pollset_t *pollset;
    apr_pollcb_t *pollcb;
    apr_pollfd_t pfd, ppfd;
    apr_file_t *kf, *prd, *pwr;
    apr_os_file_t kfd;
    const apr_pollfd_t *descriptors;
    apr_int32_t num;
    apr_status_t rv;
    int calls = 0;

    if (apr_pollset_create_ex(&pollset, 4, p, APR_POLLSET_NODEFAULT,
                              APR_POLLSET_KQUEUE) != APR_SUCCESS) {
        ABTS_NOT_IMPL(tc, "kqueue not supported");
        return;
    }
    rv = apr_pollcb_create_ex(&pollcb, 4, p, APR_POLLSET_NODEFAULT,
                              APR_POLLSET_KQUEUE);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);

    kfd = kqueue();
    ABTS_ASSERT(tc, "kqueue()", kfd >= 0);
    rv = apr_os_file_put(&kf, &kfd, 0, p);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    /* Readable as a kqueue with an event pending */
    rv = apr_file_pipe_create(&prd, &pwr, p);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    {
        struct kevent ev;
        apr_os_file_t pfd_w;

        apr_os_file_get(&pfd_w, pwr);
        EV_SET(&ev, pfd_w, EVFILT_WRITE, EV_ADD, 0, 0, NULL);
        ABTS_INT_EQUAL(tc, 0, kevent(kfd, &ev, 1, NULL, 0, NULL));
    }

    memset(&pfd, 0, sizeof(pfd));
    pfd.desc_type = APR_POLL_FILE;
    pfd.desc.f = kf;
    pfd.reqevents = APR_POLLIN | APR_POLLOUT;
    rv = apr_pollset_add(pollset, &pfd);
    ABTS_ASSERT(tc, "pollset add fails", rv != APR_SUCCESS);
    rv = apr_pollcb_add(pollcb, &pfd);
    ABTS_ASSERT(tc, "pollcb add fails", rv != APR_SUCCESS);

    rv = apr_pollcb_poll(pollcb, apr_time_from_msec(100), count_pollcb_cb,
                         &calls);
    ABTS_INT_EQUAL(tc, APR_TIMEUP, rv);
    ABTS_INT_EQUAL(tc, 0, calls);

    memset(&ppfd, 0, sizeof(ppfd));
    ppfd.desc_type = APR_POLL_FILE;
    ppfd.desc.f = prd; /* never readable */
    ppfd.reqevents = APR_POLLIN;
    rv = apr_pollset_add(pollset, &ppfd);
    ABTS_INT_EQUAL(tc, APR_SUCCESS, rv);
    num = -1;
    rv = apr_pollset_poll(pollset, apr_time_from_msec(100), &num,
                          &descriptors);
    ABTS_INT_EQUAL(tc, APR_TIMEUP, rv);
    ABTS_INT_EQUAL(tc, 0, num);

    apr_pollset_remove(pollset, &ppfd);
    apr_pollset_destroy(pollset);
    apr_file_close(kf);
    apr_file_close(prd);
    apr_file_close(pwr);
}
#endif

abts_suite *testpoll(abts_suite *suite)
{
    apr_size_t i;

    suite = ADD_SUITE(suite)

    abts_run_test(suite, create_all_sockets, NULL);

#ifdef OLD_POLL_INTERFACE
    abts_run_test(suite, setup_small_poll, NULL);
    abts_run_test(suite, setup_large_poll, NULL);
    abts_run_test(suite, nomessage, NULL);
    abts_run_test(suite, send_2, NULL);
    abts_run_test(suite, recv_2_send_1, NULL);
    abts_run_test(suite, send_2_signaled_1, NULL);
    abts_run_test(suite, recv_1_send_0, NULL);
    abts_run_test(suite, clear_all_signalled, NULL);
    abts_run_test(suite, send_large_pollarray, NULL);
    abts_run_test(suite, recv_large_pollarray, NULL);
#endif

    run_impl_tests(suite);
    abts_run_test(suite, pollcb_oneshot, NULL);
    abts_run_test(suite, pollset_oneshot, NULL);
    abts_run_test(suite, pollset_edge, NULL);
    abts_run_test(suite, pollset_oneshot_readd, NULL);
    abts_run_test(suite, pollset_remove_polled, NULL);
    abts_run_test(suite, pollset_reused_closed, NULL);
    abts_run_test(suite, pollset_closed_returned, NULL);
    abts_run_test(suite, pollset_nocopy, NULL);
    abts_run_test(suite, pollset_reset, NULL);
    abts_run_test(suite, pollset_edge_oneshot, NULL);
    abts_run_test(suite, pollset_exclusive, NULL);
#if APR_HAS_THREADS
    abts_run_test(suite, pollset_threadsafe, NULL);
    abts_run_test(suite, pollset_threadsafe_remove_close, NULL);
    abts_run_test(suite, pollset_threadsafe_stress,
                  (void *)&stress_cases[0]);
    abts_run_test(suite, pollset_threadsafe_stress,
                  (void *)&stress_cases[1]);
    abts_run_test(suite, pollset_threadsafe_stress,
                  (void *)&stress_cases[2]);
    abts_run_test(suite, pollset_threadsafe_stress,
                  (void *)&stress_cases[3]);
    abts_run_test(suite, poll_implicit_wakeup, NULL);
#endif
    for (i = 0; i < NUM_POLLCB_CONTRACT_METHODS; i++) {
        void *m = (void *)&pollcb_contract_methods[i];

        /* A method not built here isn't one not implemented (no options) */
        if (!apr_poll_method_options(pollcb_contract_methods[i])) {
            continue;
        }
        abts_run_test(suite, pollcb_remove_in_cb, m);
        abts_run_test(suite, pollcb_add_remove_in_cb, m);
        abts_run_test(suite, pollcb_slot_reuse_in_cb, m);
        abts_run_test(suite, pollcb_rearm_other_in_cb, m);
        abts_run_test(suite, pollcb_free_other_in_cb, m);
        abts_run_test(suite, pollcb_in_out_readd_in_cb, m);
        abts_run_test(suite, pollcb_oneshot_cb_error, m);
        abts_run_test(suite, pollcb_edge_cb_error, m);
        abts_run_test(suite, pollcb_wakeup_ready, m);
        abts_run_test(suite, pollcb_poll_in_cb, m);
        abts_run_test(suite, pollcb_wakeup_cb_error, m);
        abts_run_test(suite, pollcb_exclusive, m);
        abts_run_test(suite, pollcb_readd_after_remove, m);
        abts_run_test(suite, pollcb_edge_readd, m);
#if APR_HAVE_UNISTD_H && !defined(WIN32)
        abts_run_test(suite, pollcb_high_fds, m);
#endif
#if APR_HAS_THREADS
        abts_run_test(suite, pollcb_threadsafe, m);
        abts_run_test(suite, pollcb_threadsafe_remove_close, m);
        abts_run_test(suite, pollcb_remove_waits_cb, m);
        abts_run_test(suite, pollcb_remove_other_no_wait, m);
        abts_run_test(suite, pollcb_remove_rearmed_in_cb, m);
        abts_run_test(suite, pollcb_remove_reused_fd, m);
        abts_run_test(suite, pollcb_remove_reopened_in_cb, m);
        abts_run_test(suite, pollcb_remove_waits_once, m);
        abts_run_test(suite, pollcb_threadsafe_stress, m);
#endif
    }
    abts_run_test(suite, pollset_poller, NULL);
    abts_run_test(suite, pollset_poller_disarmed, NULL);
    abts_run_test(suite, pollset_oneshot_remove_both, NULL);
    abts_run_test(suite, pollset_readd_after_remove, NULL);
    abts_run_test(suite, pollset_edge_readd, NULL);
#ifdef TEST_KQUEUE_FD
    abts_run_test(suite, kqueue_failed_add, NULL);
#endif
#if APR_HAS_THREADS
    abts_run_test(suite, pollset_poller_readd, NULL);
#endif
    abts_run_test(suite, methods_options, NULL);
    abts_run_test(suite, connect_failed, NULL);
    abts_run_test(suite, urgent_data, NULL);
    abts_run_test(suite, apr_poll_returned_only, NULL);
#ifdef WIN32
    abts_run_test(suite, apr_poll_too_many, NULL);
#endif
    abts_run_test(suite, pollset_rdhup, NULL);
    abts_run_test(suite, pollcb_rdhup, NULL);
    abts_run_test(suite, poll_rdhup, NULL);
    abts_run_test(suite, close_all_sockets, NULL);
#ifdef WIN32
    abts_run_test(suite, use_afd, NULL);
    abts_run_test(suite, create_all_sockets, NULL);
    run_impl_tests(suite);
    abts_run_test(suite, close_all_sockets, NULL);
    abts_run_test(suite, use_default, NULL);
#endif
    abts_run_test(suite, pollset_default, NULL);
    abts_run_test(suite, pollcb_default, NULL);
    abts_run_test(suite, justsleep, NULL);

    return suite;
}

