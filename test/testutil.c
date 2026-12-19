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

#include <stdio.h>
#include <stdlib.h>
#if defined(_MSC_VER)
#include <crtdbg.h>
#endif

#include "abts.h"
#include "testutil.h"
#include "apr_pools.h"

apr_pool_t *p;

/* APR_STATIC_ASSERT() at file scope (the build fails if it doesn't hold) */
APR_STATIC_ASSERT(sizeof(apr_uint32_t) == 4, "apr_uint32_t has 32 bits");

/* APR_CONCAT() expands its arguments before concatenating them */
#define TESTUTIL_ONE 1
APR_STATIC_ASSERT(APR_CONCAT(TESTUTIL_ONE, 0) == 10, "APR_CONCAT() expands");

void apr_assert_success(abts_case* tc, const char* context, apr_status_t rv,
                        int lineno)
{
    if (rv == APR_ENOTIMPL) {
        abts_not_impl(tc, context, lineno);
    } else if (rv != APR_SUCCESS) {
        char buf[STRING_MAX], ebuf[128];
        sprintf(buf, "%s (%d): %s\n", context, rv,
                apr_strerror(rv, ebuf, sizeof ebuf));
        abts_fail(tc, buf, lineno);
    }
}

void apr_assert_failure(abts_case* tc, const char* context, apr_status_t rv,
                        int lineno)
{
    if (rv == APR_ENOTIMPL) {
        abts_not_impl(tc, context, lineno);
    } else if (rv == APR_SUCCESS) {
        char buf[STRING_MAX];
        sprintf(buf, "%s (%d): expected failure, got success\n", context, rv);
        abts_fail(tc, buf, lineno);
    }
}

void initialize(void) {
    /* At block scope, twice (the same declaration may repeat) */
    APR_STATIC_ASSERT(sizeof(apr_uint64_t) == 8, "apr_uint64_t has 64 bits");
    APR_STATIC_ASSERT(sizeof(apr_byte_t) == 1, "apr_byte_t is a byte");

    apr_initialize();
    atexit(apr_terminate);

    apr_pool_create(&p, NULL);

#if _MSC_VER >= 1400
    /* In release mode: Redirect abort() errors to stderr */
    _set_error_mode(_OUT_TO_STDERR);

    /* In _DEBUG mode: Redirect all debug output (E.g. assert() to stderr.
        (Ignored in release builds) */
    _CrtSetReportFile(_CRT_WARN, _CRTDBG_FILE_STDERR);
    _CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
    _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
    _CrtSetReportMode(_CRT_WARN, _CRTDBG_MODE_FILE | _CRTDBG_MODE_DEBUG);
    _CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE | _CRTDBG_MODE_DEBUG);
    _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE | _CRTDBG_MODE_DEBUG);
#endif /* _MSC_VER >= 1400 */
}
