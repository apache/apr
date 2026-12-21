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

#ifndef APR_ARCH_POLL_SLOTS_H
#define APR_ARCH_POLL_SLOTS_H

/* The slots of a pollcb whose set is kept by the kernel (epoll, kqueue,
 * port), included by those methods only.  The functions are static here
 * rather than in a C file of their own.  A platform builds only one of these
 * methods, so there is a single copy, and the lookups can be inlined.
 *
 * A slot holds the caller's apr_pollfd_t of a descriptor in the pollcb and
 * the stamp of its add.  It is found by the descriptor's fd.  The fd's upper
 * bits pick a page of slots in a directory, and its low bits the slot in the
 * page.  A page is allocated by the first add of one of its fds and freed
 * once none of its slots holds a descriptor, so the memory follows the
 * descriptors in the pollcb rather than the highest fd.  Pages and directory
 * come from calloc() and realloc() rather than the pool since adds may come
 * from any thread.  The pollcb's pool cleanup frees what remains.
 *
 * The kernel event of a descriptor carries its fd and stamp, and a report is
 * still valid if the slot holds that stamp.  Each add increments the slot's
 * stamp, and a page allocated again starts from the highest stamp of its
 * previous one, kept in the directory.  So an fd's stamp repeats only after
 * 2^32 adds to its page, page frees included.
 *
 * The caller serializes the calls with the pollcb's lock.
 */

#define POLLCB_SLOTS_PAGE_SHIFT 8
#define POLLCB_SLOTS_PAGE_SIZE  (1 << POLLCB_SLOTS_PAGE_SHIFT)
#define POLLCB_SLOTS_PAGE_MASK  (POLLCB_SLOTS_PAGE_SIZE - 1)

typedef struct {
    apr_pollfd_t *pfd;          /* the caller's, NULL if not in the pollcb */
    apr_uint32_t stamp;         /* incremented by each add */
    apr_int16_t reqevents;      /* the add's */
} pollcb_slot_t;

typedef struct {
    apr_uint32_t used;          /* slots holding a descriptor */
    pollcb_slot_t slots[POLLCB_SLOTS_PAGE_SIZE];
} pollcb_slots_page_t;

typedef struct {
    pollcb_slots_page_t *page;  /* NULL if none of its fds is in the pollcb */
    apr_uint32_t stamp;         /* where the page's stamps start */
} pollcb_slots_dir_t;

typedef struct {
    pollcb_slots_dir_t *dir;    /* indexed by fd >> POLLCB_SLOTS_PAGE_SHIFT */
    apr_size_t ndir;
} pollcb_slots_t;

/* The slot of fd if it holds a descriptor, else NULL */
static APR_INLINE pollcb_slot_t *pollcb_slot_find(const pollcb_slots_t *t,
                                                  apr_uint32_t fd)
{
    apr_size_t i = fd >> POLLCB_SLOTS_PAGE_SHIFT;
    pollcb_slot_t *slot;

    if (i >= t->ndir || !t->dir[i].page) {
        return NULL;
    }
    slot = &t->dir[i].page->slots[fd & POLLCB_SLOTS_PAGE_MASK];
    return slot->pfd ? slot : NULL;
}

/* The slot of fd, allocating its page if needed.  It is then filled by
 * pollcb_slot_set(), or released by pollcb_slot_put() if the add fails.
 */
static apr_status_t pollcb_slot_get(pollcb_slots_t *t, apr_uint32_t fd,
                                    pollcb_slot_t **slot)
{
    apr_size_t i = fd >> POLLCB_SLOTS_PAGE_SHIFT;
    pollcb_slots_page_t *page;

    if (i >= t->ndir) {
        apr_size_t n = t->ndir ? t->ndir : 8;
        pollcb_slots_dir_t *dir;

        while (n <= i) {
            n *= 2;
        }
        if (n > APR_SIZE_MAX / sizeof(*dir)) {
            return APR_ENOMEM;
        }
        dir = realloc(t->dir, n * sizeof(*dir));
        if (!dir) {
            return APR_ENOMEM;
        }
        memset(dir + t->ndir, 0, (n - t->ndir) * sizeof(*dir));
        t->dir = dir;
        t->ndir = n;
    }

    page = t->dir[i].page;
    if (!page) {
        int k;

        page = calloc(1, sizeof(*page));
        if (!page) {
            return APR_ENOMEM;
        }
        for (k = 0; k < POLLCB_SLOTS_PAGE_SIZE; k++) {
            page->slots[k].stamp = t->dir[i].stamp;
        }
        t->dir[i].page = page;
    }

    *slot = &page->slots[fd & POLLCB_SLOTS_PAGE_MASK];
    return APR_SUCCESS;
}

/* Hold the descriptor in the slot of fd (from pollcb_slot_get()), with the
 * next stamp
 */
static void pollcb_slot_set(pollcb_slots_t *t, apr_uint32_t fd,
                            apr_pollfd_t *descriptor, apr_int16_t reqevents)
{
    pollcb_slots_page_t *page = t->dir[fd >> POLLCB_SLOTS_PAGE_SHIFT].page;
    pollcb_slot_t *slot = &page->slots[fd & POLLCB_SLOTS_PAGE_MASK];

    if (!slot->pfd) {
        page->used++;
    }
    slot->pfd = descriptor;
    slot->stamp++;
    slot->reqevents = reqevents;
}

/* Empty the slot of fd, and free its page if no slot of it holds a
 * descriptor anymore (the slot can't be used after this).
 */
static void pollcb_slot_put(pollcb_slots_t *t, apr_uint32_t fd)
{
    pollcb_slots_dir_t *d = &t->dir[fd >> POLLCB_SLOTS_PAGE_SHIFT];
    pollcb_slots_page_t *page = d->page;
    pollcb_slot_t *slot = &page->slots[fd & POLLCB_SLOTS_PAGE_MASK];

    if (slot->pfd) {
        slot->pfd = NULL;
        page->used--;
    }
    if (!page->used) {
        /* The next page starts from the highest stamp of this one */
        apr_uint32_t max = 0;
        int k;

        for (k = 0; k < POLLCB_SLOTS_PAGE_SIZE; k++) {
            apr_uint32_t n = page->slots[k].stamp - d->stamp;
            if (max < n) {
                max = n;
            }
        }
        d->stamp += max;
        d->page = NULL;
        free(page);
    }
}

/* Free the slots (the pollcb's pool cleanup) */
static apr_status_t pollcb_slots_cleanup(void *data)
{
    pollcb_slots_t *t = data;
    apr_size_t i;

    for (i = 0; i < t->ndir; i++) {
        free(t->dir[i].page);
    }
    free(t->dir);
    t->dir = NULL;
    t->ndir = 0;
    return APR_SUCCESS;
}

#endif /* APR_ARCH_POLL_SLOTS_H */
