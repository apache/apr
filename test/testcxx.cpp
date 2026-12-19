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

/* A compile-only check that the public headers, and the macros applications
 * use from them, work from C++.  Run by the Linux CI workflow, or by hand
 * after configure, e.g.:
 *   g++ -std=c++98 -Wall -Wextra -Wshadow -pedantic -Werror -fsyntax-only \
 *       -Iinclude test/testcxx.cpp
 */

#include "apr.h"
#include "apr_allocator.h"
#include "apr_anylock.h"
#include "apr_atomic.h"
#include "apr_base64.h"
#include "apr_buckets.h"
#include "apr_buffer.h"
#include "apr_crypto.h"
#include "apr_cstr.h"
#include "apr_date.h"
#include "apr_dbd.h"
#include "apr_dbm.h"
#include "apr_dso.h"
#include "apr_encode.h"
#include "apr_env.h"
#include "apr_errno.h"
#include "apr_escape.h"
#include "apr_file_info.h"
#include "apr_file_io.h"
#include "apr_fnmatch.h"
#include "apr_general.h"
#include "apr_getopt.h"
#include "apr_global_mutex.h"
#include "apr_hash.h"
#include "apr_hooks.h"
#include "apr_inherit.h"
#include "apr_jose.h"
#include "apr_json.h"
#include "apr_ldap.h"
#include "apr_lib.h"
#include "apr_md4.h"
#include "apr_md5.h"
#include "apr_memcache.h"
#include "apr_mmap.h"
#include "apr_network_io.h"
#include "apr_optional.h"
#include "apr_optional_hooks.h"
#include "apr_perms_set.h"
#include "apr_poll.h"
#include "apr_pools.h"
#include "apr_portable.h"
#include "apr_proc_mutex.h"
#include "apr_queue.h"
#include "apr_random.h"
#include "apr_redis.h"
#include "apr_reslist.h"
#include "apr_ring.h"
#include "apr_rmm.h"
#include "apr_sdbm.h"
#include "apr_sha1.h"
#include "apr_shm.h"
#include "apr_signal.h"
#include "apr_siphash.h"
#include "apr_skiplist.h"
#include "apr_strings.h"
#include "apr_strmatch.h"
#include "apr_tables.h"
#include "apr_thread_cond.h"
#include "apr_thread_mutex.h"
#include "apr_thread_pool.h"
#include "apr_thread_proc.h"
#include "apr_thread_rwlock.h"
#include "apr_time.h"
#include "apr_uri.h"
#include "apr_user.h"
#include "apr_uuid.h"
#include "apr_version.h"
#include "apr_xlate.h"
#include "apr_xml.h"

/* APR_STATIC_ASSERT() inside and outside extern "C", where a declaration
 * with language linkage would conflict
 */
extern "C" {
APR_STATIC_ASSERT(sizeof(apr_int32_t) == 4, "apr_int32_t has 32 bits");
}
APR_STATIC_ASSERT(sizeof(apr_int16_t) == 2, "apr_int16_t has 16 bits");

namespace testcxx {
APR_STATIC_ASSERT(sizeof(apr_byte_t) == 1, "apr_byte_t is a byte");
}

/* APR_CONCAT() expands its arguments before concatenating them, as
 * APR_STRINGIFY() does
 */
#define TESTCXX_ONE 1
APR_STATIC_ASSERT(APR_CONCAT(TESTCXX_ONE, 0) == 10, "APR_CONCAT() expands");
APR_STATIC_ASSERT(sizeof(APR_STRINGIFY(TESTCXX_ONE)) == 2,
                  "APR_STRINGIFY() expands");

/* A ring, as APR_RING_* expect its elements */
struct testcxx_elem {
    APR_RING_ENTRY(testcxx_elem) link;
    int value;
};
APR_RING_HEAD(testcxx_ring, testcxx_elem);

APR_STATIC_ASSERT(APR_OFFSETOF(struct testcxx_elem, value) > 0,
                  "APR_OFFSETOF() of a member");

#if APR_HAS_THREAD_LOCAL
static APR_THREAD_LOCAL int testcxx_tls;
#endif

int testcxx_uses(apr_array_header_t *arr, apr_bucket_brigade *bb);
int testcxx_uses(apr_array_header_t *arr, apr_bucket_brigade *bb)
{
    struct testcxx_ring ring;
    struct testcxx_elem elem, *e;
    int sum = 0;

    /* Twice in a function and in an inner block: no use shadows another */
    APR_STATIC_ASSERT(sizeof(apr_uint64_t) == 8, "apr_uint64_t has 64 bits");
    APR_STATIC_ASSERT(sizeof(apr_uint32_t) == 4, "apr_uint32_t has 32 bits");
    {
        APR_STATIC_ASSERT(sizeof(apr_uint16_t) == 2, "apr_uint16_t has 16 bits");
    }

    APR_RING_INIT(&ring, testcxx_elem, link);
    APR_RING_ELEM_INIT(&elem, link);
    elem.value = 1;
    APR_RING_INSERT_TAIL(&ring, &elem, testcxx_elem, link);
    for (e = APR_RING_FIRST(&ring); e != APR_RING_SENTINEL(&ring, testcxx_elem, link);
         e = APR_RING_NEXT(e, link)) {
        sum += e->value;
    }
    APR_RING_REMOVE(&elem, link);

    APR_ARRAY_PUSH(arr, int) = sum;
    sum += APR_ARRAY_IDX(arr, 0, int);

    if (!APR_BRIGADE_EMPTY(bb)) {
        apr_bucket *b = APR_BRIGADE_FIRST(bb);
        if (APR_BUCKET_IS_EOS(b)) {
            sum++;
        }
    }

#if APR_HAS_THREAD_LOCAL
    sum += testcxx_tls;
#endif

    return sum;
}
