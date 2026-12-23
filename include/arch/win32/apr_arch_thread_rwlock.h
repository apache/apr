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

#ifndef THREAD_RWLOCK_H
#define THREAD_RWLOCK_H

#include "apr_thread_rwlock.h"

/* Slim Reader/Writer locks exist since Windows Vista but can only be tried
 * since Windows 7, so they are used if the system running APR has it all,
 * otherwise the lock is made of a mutex, an event and a counter.  Build with
 * APR_USE_SRWLOCK=0 to always use the latter.
 */
#ifndef APR_USE_SRWLOCK
#if _WIN32_WINNT >= 0x0600
#define APR_USE_SRWLOCK 1
#else
#define APR_USE_SRWLOCK 0
#endif
#endif

struct apr_thread_rwlock_t {
    apr_pool_t *pool;
#if APR_USE_SRWLOCK
    int         is_srwlock;     /* whether srwlock or the below is used */
    int         has_wrlock;     /* whether srwlock is locked for writing */
    SRWLOCK     srwlock;
#endif
    HANDLE      write_mutex;
    HANDLE      read_event;
    LONG        readers;
};

#endif  /* THREAD_RWLOCK_H */

