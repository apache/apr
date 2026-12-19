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

#ifndef APR_ALLOCATOR_H
#define APR_ALLOCATOR_H

/**
 * @file apr_allocator.h
 * @brief APR Internal Memory Allocation
 */

#include "apr.h"
#include "apr_errno.h"
#define APR_WANT_MEMFUNC /**< For no good reason? */
#include "apr_want.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup apr_allocator Internal Memory Allocation
 * @ingroup APR
 * @{
 */

/** the allocator structure */
typedef struct apr_allocator_t apr_allocator_t;
/** the structure which holds information about the allocation */
typedef struct apr_memnode_t apr_memnode_t;

/** basic memory node structure
 * @note The next, ref and first_avail fields are available for use by the
 *       caller of apr_allocator_alloc(), the remaining fields are read-only.
 *       The next field has to be used with caution and sensibly set when the
 *       memnode is passed back to apr_allocator_free().  See apr_allocator_free()
 *       for details.
 *       The caller need not restore ref, free_index or first_avail before
 *       giving the node back.
 * @invariant A node is the first bytes of (index + 1) * BOUNDARY_SIZE bytes
 *            (see apr_pools.c), and endp points just past them.
 * @invariant No byte of a node is in another node. A node is in one free
 *            list of one allocator, or in one pool's ring, or held by
 *            whatever it was allocated for and has not yet given back.
 * @invariant In a pool, the bytes from the header to first_avail are blocks
 *            that have been allocated, and the pool itself if it is in this
 *            node; those from first_avail to endp are free. first_avail is
 *            a multiple of 8.
 */
struct apr_memnode_t {
    apr_memnode_t *next;            /**< next memnode */
    apr_memnode_t **ref;            /**< reference to self */
    apr_uint32_t   index;           /**< size */
    apr_uint32_t   free_index;      /**< how much free */
    char          *first_avail;     /**< pointer to first free memory */
    char          *endp;            /**< pointer to end of free memory */
};

/** The base size of a memory node - aligned.  */
#define APR_MEMNODE_T_SIZE APR_ALIGN_DEFAULT(sizeof(apr_memnode_t))

/** Symbolic constants */
#define APR_ALLOCATOR_MAX_FREE_UNLIMITED 0

/**
 * Create a new allocator, from which apr_allocator_alloc() may then
 * allocate nodes.
 * @param allocator Where the new allocator is put.
 * @return APR_SUCCESS, or APR_ENOMEM if the memory for the allocator
 *         cannot be allocated.
 * @pre allocator points to a pointer the caller may write.
 * @post If the result is APR_SUCCESS, *allocator is an allocator that has
 *       been created, as apr_allocator_alloc() and apr_allocator_free()
 *       require: its free lists hold no nodes, no threshold is set
 *       (APR_ALLOCATOR_MAX_FREE_UNLIMITED, see apr_allocator_max_free_set()),
 *       and it has no owner and no mutex.
 * @post If the result is APR_SUCCESS, the allocator shares no byte with any
 *       object, pool or allocator the caller may already use.
 * @post If the result is not APR_SUCCESS, *allocator is NULL.
 * @post Nothing else the caller may use is changed, other than errno.
 * @remark The allocator, and the nodes it keeps, are given back to the
 *         system only by apr_allocator_destroy(): call it, or make a pool
 *         whose allocator it is its owner (apr_allocator_owner_set()), so
 *         that the pool's destruction destroys it.
 * @remark It uses nothing another thread may be using, so several threads
 *         may call it at once.
 */
APR_DECLARE(apr_status_t) apr_allocator_create(apr_allocator_t **allocator)
                          __attribute__((nonnull(1)));

/**
 * Destroy an allocator: give the nodes in its free lists back to the
 * system, and the allocator itself with them.
 * @param allocator The allocator to be destroyed
 * @pre allocator has been created and not destroyed.
 * @pre If allocator has an owner (see apr_allocator_owner_set()), this is
 *      the call that apr_pool_destroy() of the owner makes: nothing else
 *      may destroy an allocator that has an owner.
 * @pre Every pool that has allocator, other than its owner, has been
 *      destroyed.
 * @pre Once the call is made, nothing uses allocator again: no thread
 *      allocates from it, gives nodes back to it, reads or sets its owner,
 *      mutex or threshold, creates a pool with it, or destroys it again.
 * @post The memory of the allocator, and of every node in its free lists,
 *       is given back to the system. The caller may no longer read or
 *       write the allocator.
 * @post Nodes allocated from allocator and not given back to it are not
 *       touched: whoever holds them may still use their bytes, but may not
 *       give them back, and their memory is not given back to the system.
 * @post allocator's mutex, if it has one, is neither locked nor destroyed.
 * @post Nothing else the caller may use is changed, other than errno.
 */
APR_DECLARE(void) apr_allocator_destroy(apr_allocator_t *allocator)
                  __attribute__((nonnull(1)));

/**
 * Allocate a block of mem from the allocator: a node, whose bytes from
 * first_avail to endp the caller may use until it gives the node back with
 * apr_allocator_free().
 * @param allocator The allocator to allocate from
 * @param size The size of the mem to allocate (excluding the
 *        memnode structure)
 * @return The node. NULL only if the memory cannot be allocated
 * @pre allocator has been created, and is not destroyed before the call
 *      returns.
 * @pre If allocator has no mutex, then during the call no other thread uses
 *      it, or a pool whose allocator it is, or creates a pool with it.
 * @pre If allocator has a mutex, the calling thread does not hold it.
 * @post If the result is not NULL, it is a node held by the caller (see
 *       apr_memnode_t). Its next is NULL, its first_avail is
 *       APR_MEMNODE_T_SIZE bytes from its start and a multiple of 8, and its
 *       endp is at least size bytes after first_avail. What its ref and
 *       free_index hold is unspecified.
 * @post If the result is not NULL, the caller may read and write the bytes
 *       from that first_avail to endp until it gives the node back. What
 *       they hold at first is unspecified.
 * @post Nothing else the caller may use is changed, other than errno.
 * @remark If size is 0 the node may have no bytes for the caller.
 * @remark A size of 2^43 bytes or more may be refused, as if the memory
 *         could not be allocated. (The exact limit depends on the build.)
 */
APR_DECLARE(apr_memnode_t *) apr_allocator_alloc(apr_allocator_t *allocator,
                                                 apr_size_t size)
                             __attribute__((nonnull(1)));

/**
 * Free a list of blocks of mem, giving them back to the allocator.
 * @param allocator The allocator to give the mem back to
 * @param memnode The first node of the list to give back. The nodes are
 *        linked by their next fields, and the list ends with a node whose
 *        next is NULL.
 * @pre allocator has been created, and is not destroyed before the call
 *      returns.
 * @pre Each node in the list was allocated from allocator and is still held
 *      by the caller: it is in no free list and no pool's ring (see
 *      apr_memnode_t), and it appears in the list once. Once the call is
 *      made, nothing else uses the nodes or gives them back.
 * @pre Each node's index and endp are as allocation left them; its ref,
 *      free_index and first_avail, and its bytes, may hold anything.
 * @pre If allocator has no mutex, then during the call no other thread uses
 *      it, or a pool whose allocator it is, or creates a pool with it.
 * @pre If allocator has a mutex, the calling thread does not hold it.
 * @post Each node is either kept in one of allocator's free lists, from
 *       which apr_allocator_alloc() may return it again, or its memory is
 *       given back to the system. If no threshold is set
 *       (APR_ALLOCATOR_MAX_FREE_UNLIMITED, the default) every node is kept;
 *       otherwise no node is kept that would raise the total size kept
 *       above the threshold set with apr_allocator_max_free_set().
 * @post The caller may no longer read or write the nodes or their bytes.
 * @post Nothing else the caller may use is changed, other than errno.
 */
APR_DECLARE(void) apr_allocator_free(apr_allocator_t *allocator,
                                     apr_memnode_t *memnode)
                  __attribute__((nonnull(1,2)));

/**
 * Get the page/boundary size.
 * @return The page size
 */
APR_DECLARE(apr_size_t) apr_allocator_page_size(void);

/**
 * Setup the minimum allocation order (in 2^order pages).
 * @param order The order to set
 * @return APR_SUCCESS, or APR_EINVAL if @a order above 9.
 * @note Default is order-1 (e.g. 8K on systems with 4K pages).
 * @remark Should be done at initialization time, never concurrently.
 */
APR_DECLARE(apr_status_t) apr_allocator_min_order_set(unsigned int order);

/**
 * Get the true size that would be allocated for the given size (including
 * the header and alignment).
 * @param allocator The allocator from which to the memory would be allocated
 * @param size The size to align
 * @return The aligned size (or zero on apr_size_t overflow)
 */
APR_DECLARE(apr_size_t) apr_allocator_align(apr_allocator_t *allocator,
                                            apr_size_t size);

#include "apr_pools.h"

/**
 * Set the owner of the allocator
 * @param allocator The allocator to set the owner for
 * @param pool The pool that is to own the allocator
 * @remark Typically pool is the highest level pool using the allocator
 */
/*
 * XXX: see if we can come up with something a bit better.  Currently
 * you can make a pool an owner, but if the pool doesn't use the allocator
 * the allocator will never be destroyed.
 */
APR_DECLARE(void) apr_allocator_owner_set(apr_allocator_t *allocator,
                                          apr_pool_t *pool)
                  __attribute__((nonnull(1)));

/**
 * Get the current owner of the allocator
 * @param allocator The allocator to get the owner from
 */
APR_DECLARE(apr_pool_t *) apr_allocator_owner_get(apr_allocator_t *allocator)
                          __attribute__((nonnull(1)));

/**
 * Set the current threshold at which the allocator should start
 * giving blocks back to the system.
 * @param allocator The allocator to set the threshold on
 * @param size The threshold.  0 == unlimited.
 */
APR_DECLARE(void) apr_allocator_max_free_set(apr_allocator_t *allocator,
                                             apr_size_t size)
                  __attribute__((nonnull(1)));

#include "apr_thread_mutex.h"

#if APR_HAS_THREADS
/**
 * Set a mutex for the allocator to use, or NULL for none. While an
 * allocator has a mutex, several threads may use it, and pools whose
 * allocator it is, at once: see the preconditions of
 * apr_allocator_alloc(), apr_allocator_free() and apr_palloc().
 * @param allocator The allocator to set the mutex for
 * @param mutex The mutex, or NULL for none
 * @pre allocator has been created and not destroyed.
 * @pre During the call no other thread uses allocator (allocates from it,
 *      gives nodes back to it, reads or sets its owner, mutex or
 *      threshold, or destroys it), or uses a pool whose allocator it is,
 *      or creates a pool with it, whether or not allocator has a mutex.
 * @pre If mutex is not NULL, it has been created with
 *      apr_thread_mutex_create() and not destroyed, and it is not the mutex
 *      of another allocator.
 * @pre If mutex is not NULL, nothing uses allocator, or a pool whose
 *      allocator it is, or creates a pool with it, while mutex is
 *      allocator's mutex but has been destroyed, as it is once the pool it
 *      was allocated from has been cleared or destroyed.
 * @post allocator's mutex is mutex: later calls that use allocator, or a
 *       pool whose allocator it is, have the preconditions their comments
 *       give for an allocator with a mutex, or, if mutex is NULL, for one
 *       without.
 * @post Neither mutex nor the mutex allocator had before, if any, is
 *       locked, unlocked or destroyed.
 * @post Nothing else the caller may use is changed.
 * @remark A use by another thread is not during the call if it happens
 *         before the call or after it (C11 5.1.2.4): in a thread started
 *         after the call returns, say.
 * @remark The mutex remains the caller's: nothing that uses allocator
 *         destroys it, apr_allocator_destroy() included. It is destroyed
 *         with apr_thread_mutex_destroy(), or with the pool it was
 *         allocated from. If allocator's owner has allocator (see
 *         apr_allocator_owner_set()), apr_pool_destroy() of the owner sets
 *         allocator's mutex to NULL once the owner's cleanups have run, so
 *         the mutex may be allocated from the owner, as
 *         apr_pool_initialize() does for the global allocator.
 * @remark A mutex does not let one pool be used by two threads at once
 *         (see apr_palloc()): it lets threads that each use their own pools
 *         share allocator.
 */
APR_DECLARE(void) apr_allocator_mutex_set(apr_allocator_t *allocator,
                                          apr_thread_mutex_t *mutex)
                  __attribute__((nonnull(1)));

/**
 * Get the mutex currently set for the allocator
 * @param allocator The allocator
 * @return The mutex last set with apr_allocator_mutex_set(), or NULL if
 *         none has been set since allocator was created.
 * @pre allocator has been created and not destroyed.
 * @pre During the call no other thread sets allocator's mutex, with
 *      apr_allocator_mutex_set() or by destroying allocator's owner. Other
 *      threads may use allocator, and pools whose allocator it is, as the
 *      functions they call allow.
 * @post Nothing the caller may use is changed.
 */
APR_DECLARE(apr_thread_mutex_t *) apr_allocator_mutex_get(
                                          apr_allocator_t *allocator)
                                  __attribute__((nonnull(1)));

#endif /* APR_HAS_THREADS */

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* !APR_ALLOCATOR_H */
