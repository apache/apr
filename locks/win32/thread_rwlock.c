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

#include "apr.h"
#include "apr_private.h"
#include "apr_general.h"
#include "apr_strings.h"
#include "apr_arch_thread_rwlock.h"
#include "apr_portable.h"
#include "apr_arch_misc.h"

static apr_status_t thread_rwlock_cleanup(void *data)
{
    apr_thread_rwlock_t *rwlock = data;

    if (! CloseHandle(rwlock->read_event))
        return apr_get_os_error();

    if (! CloseHandle(rwlock->write_mutex))
        return apr_get_os_error();

    return APR_SUCCESS;
}

APR_DECLARE(apr_status_t)apr_thread_rwlock_create(apr_thread_rwlock_t **rwlock,
                                                  apr_pool_t *pool)
{
    *rwlock = apr_pcalloc(pool, sizeof(**rwlock));

    (*rwlock)->pool = pool;

#if APR_USE_SRWLOCK
    if (APR_HAVE_LATE_DLL_FUNC(TryAcquireSRWLockShared)
        && APR_HAVE_LATE_DLL_FUNC(TryAcquireSRWLockExclusive)) {
        /* No handle to close, hence no cleanup */
        InitializeSRWLock(&(*rwlock)->srwlock);
        (*rwlock)->is_srwlock = 1;
        return APR_SUCCESS;
    }
#endif

    if (! ((*rwlock)->read_event = CreateEvent(NULL, TRUE, FALSE, NULL))) {
        *rwlock = NULL;
        return apr_get_os_error();
    }

    if (! ((*rwlock)->write_mutex = CreateMutex(NULL, FALSE, NULL))) {
        CloseHandle((*rwlock)->read_event);
        *rwlock = NULL;
        return apr_get_os_error();
    }

    apr_pool_cleanup_register(pool, *rwlock, thread_rwlock_cleanup,
                              apr_pool_cleanup_null);

    return APR_SUCCESS;
}

static apr_status_t apr_thread_rwlock_rdlock_core(apr_thread_rwlock_t *rwlock,
                                                  DWORD  milliseconds)
{
    DWORD   code = WaitForSingleObject(rwlock->write_mutex, milliseconds);

    if (code == WAIT_FAILED)
        return apr_get_os_error();
    if (code == WAIT_TIMEOUT)
        return APR_EBUSY;

    /* We've successfully acquired the writer mutex, we can't be locked
     * for write, so it's OK to add the reader lock.  With the mutex held
     * the readers counter can only decrease, on unlock.
     */
    InterlockedIncrement(&rwlock->readers);

    if (! ReleaseMutex(rwlock->write_mutex))
        return apr_get_os_error();

    return APR_SUCCESS;
}

APR_DECLARE(apr_status_t) apr_thread_rwlock_rdlock(apr_thread_rwlock_t *rwlock)
{
#if APR_USE_SRWLOCK
    if (rwlock->is_srwlock) {
        AcquireSRWLockShared(&rwlock->srwlock);
        return APR_SUCCESS;
    }
#endif

    return apr_thread_rwlock_rdlock_core(rwlock, INFINITE);
}

APR_DECLARE(apr_status_t)
apr_thread_rwlock_tryrdlock(apr_thread_rwlock_t *rwlock)
{
#if APR_USE_SRWLOCK
    if (rwlock->is_srwlock) {
        if (! apr_winapi_TryAcquireSRWLockShared(&rwlock->srwlock))
            return APR_EBUSY;
        return APR_SUCCESS;
    }
#endif

    return apr_thread_rwlock_rdlock_core(rwlock, 0);
}

static apr_status_t
apr_thread_rwlock_wrlock_core(apr_thread_rwlock_t *rwlock, DWORD milliseconds)
{
    apr_status_t rv;
    DWORD   code = WaitForSingleObject(rwlock->write_mutex, milliseconds);

    if (code == WAIT_FAILED)
        return apr_get_os_error();
    if (code == WAIT_TIMEOUT)
        return APR_EBUSY;

    /* We've got the writer lock but we have to wait for all readers to
     * unlock before it's ok to use it.  The last reader to unlock drops the
     * counter to zero and then sets the event, by which time another reader
     * may hold the lock, so an event which is set says nothing about the
     * counter.  Always check the latter, after having reset the event so as
     * to not miss the one of the last reader.
     */
    for (;;) {
        if (! ResetEvent(rwlock->read_event)) {
            rv = apr_get_os_error();
            break;
        }
        if (! InterlockedCompareExchange(&rwlock->readers, 0, 0))
            return APR_SUCCESS;

        /* Must wait for readers to finish before returning, unless this
         * is an trywrlock (milliseconds == 0):
         */
        if (! milliseconds) {
            rv = APR_EBUSY;
            break;
        }
        code = WaitForSingleObject(rwlock->read_event, milliseconds);
        if (code == WAIT_FAILED) {
            rv = apr_get_os_error();
            break;
        }
    }

    /* Unable to wait for readers to finish, release write lock: */
    if (! ReleaseMutex(rwlock->write_mutex))
        return apr_get_os_error();

    return rv;
}

APR_DECLARE(apr_status_t) apr_thread_rwlock_wrlock(apr_thread_rwlock_t *rwlock)
{
#if APR_USE_SRWLOCK
    if (rwlock->is_srwlock) {
        AcquireSRWLockExclusive(&rwlock->srwlock);
        rwlock->has_wrlock = 1;
        return APR_SUCCESS;
    }
#endif

    return apr_thread_rwlock_wrlock_core(rwlock, INFINITE);
}

APR_DECLARE(apr_status_t)apr_thread_rwlock_trywrlock(apr_thread_rwlock_t *rwlock)
{
#if APR_USE_SRWLOCK
    if (rwlock->is_srwlock) {
        if (! apr_winapi_TryAcquireSRWLockExclusive(&rwlock->srwlock))
            return APR_EBUSY;
        rwlock->has_wrlock = 1;
        return APR_SUCCESS;
    }
#endif

    return apr_thread_rwlock_wrlock_core(rwlock, 0);
}

APR_DECLARE(apr_status_t) apr_thread_rwlock_unlock(apr_thread_rwlock_t *rwlock)
{
    apr_status_t rv = 0;

#if APR_USE_SRWLOCK
    if (rwlock->is_srwlock) {
        if (rwlock->has_wrlock) {
            /* The write lock is held, necessarily by the calling thread since
             * it wants to unlock.
             */
            rwlock->has_wrlock = 0;
            ReleaseSRWLockExclusive(&rwlock->srwlock);
        }
        else {
            ReleaseSRWLockShared(&rwlock->srwlock);
        }
        return APR_SUCCESS;
    }
#endif

    /* First, guess that we're unlocking a writer */
    if (! ReleaseMutex(rwlock->write_mutex))
        rv = apr_get_os_error();

    if (rv == APR_FROM_OS_ERROR(ERROR_NOT_OWNER)) {
        /* Nope, we must have a read lock */
        if (rwlock->readers &&
            ! InterlockedDecrement(&rwlock->readers) &&
            ! SetEvent(rwlock->read_event)) {
            rv = apr_get_os_error();
        }
        else {
            rv = 0;
        }
    }

    return rv;
}

APR_DECLARE(apr_status_t) apr_thread_rwlock_destroy(apr_thread_rwlock_t *rwlock)
{
#if APR_USE_SRWLOCK
    if (rwlock->is_srwlock)
        return APR_SUCCESS;
#endif

    return apr_pool_cleanup_run(rwlock->pool, rwlock, thread_rwlock_cleanup);
}

APR_POOL_IMPLEMENT_ACCESSOR(thread_rwlock)
