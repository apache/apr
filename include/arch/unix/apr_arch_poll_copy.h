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

#ifndef APR_ARCH_POLL_COPY_H
#define APR_ARCH_POLL_COPY_H

/* The callbacks of a pollcb that polls a copy of its set (poll, select),
 * included by those methods only.  The functions are static here rather
 * than in a C file of their own, so that they need no export and can be
 * inlined: each method's file that includes this one has its own copy.
 *
 * The ready descriptors are collected under the set's lock, each with its
 * index in the set and the stamp of its add, then called back without the
 * lock.  A result is still valid if the set holds that stamp.  The thread
 * calling back marks the descriptor being called back, so that a remove from
 * another thread waits for that callback, and a re-add by the callback
 * itself is removed again after it.
 *
 * The caller holds the set's lock for every function here but
 * pollcb_copy_init().
 */

#if APR_HAS_THREADS
#ifdef WIN32
/* The OS thread id.  apr_os_thread_current() may be NULL on a thread not
 * created by APR, if duplicating its handle failed.
 */
typedef DWORD pollcb_thread_id_t;
#define pollcb_thread_current()     GetCurrentThreadId()
#define pollcb_thread_equal(t1, t2) ((t1) == (t2))
#else
typedef apr_os_thread_t pollcb_thread_id_t;
#define pollcb_thread_current()     apr_os_thread_current()
#define pollcb_thread_equal(t1, t2) apr_os_thread_equal((t1), (t2))
#endif
#endif

/* A ready descriptor collected by apr_pollcb_poll(), to be called back */
typedef struct {
    apr_uint64_t arm_seq;       /* its stamp in the set then */
    apr_uint32_t k;             /* its index in the set then */
    apr_int16_t rtnevents;
} pollcb_copy_result_t;

typedef struct {
    pollcb_copy_result_t *results; /* the batch being called back */
    apr_uint32_t nresults;
    /* Set while apr_pollcb_poll() calls back.  It needs no lock, since only
     * the polling thread sets, clears and reads it, and the callbacks run in
     * that thread.  It doesn't detect concurrent polls, which the contract
     * forbids.
     */
    int in_callbacks;
#if APR_HAS_THREADS
    apr_thread_cond_t *called;  /* the callback of calling returned */
    pollcb_thread_id_t poller;  /* the thread calling back */
    const apr_socket_t *calling; /* the desc.s called back, NULL if none */
    int drop;                   /* a remover waits for calling's callback */
    int readded;                /* calling's callback added it back */
    apr_uint32_t ncalled;       /* callbacks returned (wraps) */
#endif
} pollcb_copy_t;

/* Allocate the batch for size descriptors, the wakeup pipe included, since
 * the batch is never larger.  Create the condition the removes wait on.
 * Inline, since poll.c builds its pollcb without threads only.
 */
static APR_INLINE apr_status_t pollcb_copy_init(pollcb_copy_t *c,
                                                apr_uint32_t size,
                                                apr_pool_t *p)
{
    c->results = apr_palloc(p, size * sizeof(pollcb_copy_result_t));
#if APR_HAS_THREADS
    return apr_thread_cond_create(&c->called, p);
#else
    return APR_SUCCESS;
#endif
}

/* Add the descriptor at index k in the set, stamped arm_seq, to the batch */
static APR_INLINE void pollcb_copy_collect(pollcb_copy_t *c,
                                           apr_uint64_t arm_seq,
                                           apr_uint32_t k,
                                           apr_int16_t rtnevents)
{
    pollcb_copy_result_t *res = &c->results[c->nresults++];

    res->arm_seq = arm_seq;
    res->k = k;
    res->rtnevents = rtnevents;
}

/* Return the index of the result res in the set, whose nelts stamps are
 * arm_seq, if the set still holds its add.  Return -1 if it was removed or
 * added again since.  The stamp identifies the add, and a remove only moves
 * descriptors down, so the search goes down from the index it had.
 */
static apr_int32_t pollcb_copy_find(const apr_uint64_t *arm_seq,
                                    apr_uint32_t nelts,
                                    const pollcb_copy_result_t *res)
{
    apr_uint32_t k = (res->k < nelts) ? res->k + 1 : nelts;

    while (k-- > 0) {
        if (arm_seq[k] == res->arm_seq) {
            return k;
        }
    }
    return -1;
}

#if APR_HAS_THREADS
/* Mark s as being called back by this thread */
static void pollcb_copy_calling(pollcb_copy_t *c, const apr_socket_t *s)
{
    c->calling = s;
    c->poller = pollcb_thread_current();
}

/* Called after the callback of c->calling.  If a remover waits for it, wake
 * it up, to run once the lock is released.  In that case, if the callback
 * itself added the descriptor back, rather than another thread, return it
 * for the caller to remove it again.  Else return NULL.
 */
static const apr_socket_t *pollcb_copy_called(pollcb_copy_t *c)
{
    const apr_socket_t *s = NULL;

    if (c->drop) {
        if (c->readded) {
            s = c->calling;
        }
        c->drop = 0;
        apr_thread_cond_broadcast(c->called);
    }
    c->readded = 0;
    c->calling = NULL;
    c->ncalled++;
    return s;
}

/* Called on an add of s.  Note for pollcb_copy_called() whether the
 * callback of s adds it back.
 */
static void pollcb_copy_adding(pollcb_copy_t *c, const apr_socket_t *s)
{
    if (s == c->calling) {
        c->readded = pollcb_thread_equal(c->poller, pollcb_thread_current());
    }
}

/* Wait for the callback of s running in another thread, lock being the
 * set's.  A remove from the callback itself doesn't wait.  If the callback
 * added s back, the poller removes it again after it.  Only the callback
 * running now is waited for.  A later callback of s is for a descriptor
 * added since, which this remove doesn't concern.
 */
static void pollcb_copy_wait_called(pollcb_copy_t *c, const apr_socket_t *s,
                                    apr_thread_mutex_t *lock)
{
    apr_uint32_t ncalled = c->ncalled;

    while (c->calling == s && c->ncalled == ncalled
           && !pollcb_thread_equal(c->poller, pollcb_thread_current())) {
        c->drop = 1;
        apr_thread_cond_wait(c->called, lock);
    }
}
#else
#define pollcb_copy_calling(c, s)           do { } while (0)
#define pollcb_copy_called(c)               ((const apr_socket_t *)NULL)
#define pollcb_copy_adding(c, s)            do { } while (0)
#define pollcb_copy_wait_called(c, s, lock) do { } while (0)
#endif

#endif /* APR_ARCH_POLL_COPY_H */
