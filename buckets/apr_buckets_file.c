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
#include "apr_general.h"
#include "apr_file_io.h"
#include "apr_buckets.h"

#if APR_HAVE_UNISTD_H
#include <unistd.h> /* for sysconf() */
#endif

#if APR_HAS_MMAP
#include "apr_mmap.h"

/* mmap support for static files based on ideas from John Heidemann's
 * patch against 1.0.5.  See
 * <http://www.isi.edu/~johnh/SOFTWARE/APACHE/index.html>.
 */

#endif /* APR_HAS_MMAP */

static void file_bucket_destroy(void *data)
{
    apr_bucket_file *f = data;

    if (apr_bucket_shared_destroy(f)) {
        /* no need to close the file here; it will get
         * done automatically when the pool gets cleaned up */
        apr_bucket_free(f);
    }
}

#if APR_HAS_MMAP
/* FILE buckets have to be at least this big to be mmap()ed: mmap() and
 * munmap() take the process' address space lock for writing, so threads
 * would serialize on them for small files, which are read instead.
 */
#ifndef APR_BUCKET_MMAP_THRESHOLD
#define APR_BUCKET_MMAP_THRESHOLD (64 * 1024)
#endif

/* Whether reading the file means reopening it by name, see
 * file_bucket_read(): that may not be the same file anymore.
 */
static int file_read_reopens(const apr_bucket_file *a)
{
#if APR_HAS_THREADS && !APR_HAS_XTHREAD_FILES
    return (apr_file_flags_get(a->fd) & APR_FOPEN_XTHREAD) != 0;
#else
    return 0;
#endif
}

/* Whether a bucket of len bytes is worth mapping rather than reading: from
 * APR_BUCKET_MMAP_THRESHOLD bytes, and only if one read doesn't cover it.
 */
static int file_mmap_worth(const apr_bucket_file *a, apr_size_t len)
{
    return len >= APR_BUCKET_MMAP_THRESHOLD && len > a->read_size;
}

/* Morph the bucket into an MMAP bucket.  Returns APR_ENOTIMPL if the file is
 * to be read instead, and APR_ENOMEM with the bucket left as it was.
 */
static apr_status_t file_make_mmap(apr_bucket *e, apr_size_t filelength,
                                   apr_off_t fileoffset, apr_pool_t *p)
{
    apr_bucket_file *a = e->data;
    apr_mmap_t *mm;
    apr_size_t maplength = filelength;
    apr_status_t rv;

    if (!a->can_mmap
        || (!file_mmap_worth(a, filelength) && !file_read_reopens(a))) {
        return APR_ENOTIMPL;
    }

    if (filelength > APR_MMAP_LIMIT) {
        if (apr_mmap_create(&mm, a->fd, fileoffset, APR_MMAP_LIMIT,
                            APR_MMAP_READ, p) != APR_SUCCESS)
        {
            return APR_ENOTIMPL;
        }
        rv = apr_bucket_split(e, APR_MMAP_LIMIT);
        if (rv != APR_SUCCESS) {
            apr_mmap_delete(mm);
            return rv;
        }
        maplength = APR_MMAP_LIMIT;
    }
    else if (apr_mmap_create(&mm, a->fd, fileoffset, filelength,
                             APR_MMAP_READ, p) != APR_SUCCESS) {
        return APR_ENOTIMPL;
    }
    if (!apr_bucket_mmap_make(e, mm, 0, maplength)) {
        if (maplength < filelength) {
            /* Undo the split. */
            apr_bucket_delete(APR_BUCKET_NEXT(e));
            e->length = filelength;
        }
        apr_mmap_delete(mm);
        return APR_ENOMEM;
    }
    file_bucket_destroy(a);
    return APR_SUCCESS;
}

/* Returns the number of bytes to read from the bucket to reach the
 * next page boundary in the file, or zero if the bucket should not be
 * split at a page boundary.  A bucket which does not start on a page
 * boundary, and which cannot be read in a single read regardless, is
 * read up to the next page boundary so that the remainder of the
 * bucket can be mapped from a page-aligned offset, provided that
 * remainder is large enough to be mapped. */
static apr_size_t file_align_length(apr_bucket_file *a, apr_size_t filelength,
                                    apr_off_t fileoffset)
{
#ifdef _SC_PAGESIZE
    long psize;

    if (!a->can_mmap || !file_mmap_worth(a, filelength)
        || file_read_reopens(a)) {
        return 0;
    }

    psize = sysconf(_SC_PAGESIZE);
    if (psize > 0 && (fileoffset & (apr_off_t)(psize - 1)) != 0) {
        apr_size_t align = (apr_size_t)(psize
                                        - (fileoffset & (apr_off_t)(psize - 1)));

        /* Only worthwhile if enough of the bucket remains beyond the
         * page boundary to be mapped. */
        if (align < filelength
            && file_mmap_worth(a, filelength - align)) {
            return align;
        }
    }
#endif
    return 0;
}
#endif

static apr_status_t file_bucket_read(apr_bucket *e, const char **str,
                                     apr_size_t *len, apr_read_type_e block)
{
    apr_bucket_file *a = e->data;
    apr_file_t *f = a->fd;
    apr_bucket *b = NULL;
    char *buf;
    apr_status_t rv;
    apr_size_t filelength = e->length;  /* bytes remaining in file past offset */
    apr_off_t fileoffset = e->start;
#if APR_HAS_THREADS && !APR_HAS_XTHREAD_FILES
    apr_int32_t flags;
#endif
#if APR_HAS_MMAP
    apr_size_t alignlength;
#endif

    *str = NULL;
    *len = 0;

#if APR_HAS_MMAP
    alignlength = file_align_length(a, filelength, fileoffset);
    if (!alignlength) {
        rv = file_make_mmap(e, filelength, fileoffset, a->readpool);
        if (rv == APR_SUCCESS) {
            return apr_bucket_read(e, str, len, block);
        }
        if (rv != APR_ENOTIMPL) {
            return rv;
        }
    }
#endif

#if APR_HAS_THREADS && !APR_HAS_XTHREAD_FILES
    if ((flags = apr_file_flags_get(f)) & APR_FOPEN_XTHREAD) {
        /* this file descriptor is shared across multiple threads and
         * this OS doesn't support that natively, so as a workaround
         * we must reopen the file into a->readpool */
        const char *fname;
        apr_file_name_get(&fname, f);

        rv = apr_file_open(&f, fname, (flags & ~APR_FOPEN_XTHREAD), 0, a->readpool);
        if (rv != APR_SUCCESS)
            return rv;

        a->fd = f;
    }
#endif

    *len = (filelength > a->read_size) ? a->read_size : filelength;
#if APR_HAS_MMAP
    if (alignlength && alignlength < *len) {
        *len = alignlength;
    }
#endif
    buf = apr_bucket_alloc(*len, e->list);
    if (!buf) {
        *len = 0;
        return APR_ENOMEM;
    }

    /* Handle offset ... */
    rv = apr_file_seek(f, APR_SET, &fileoffset);
    if (rv != APR_SUCCESS) {
        apr_bucket_free(buf);
        return rv;
    }
    rv = apr_file_read(f, buf, len);
    if (rv != APR_SUCCESS && rv != APR_EOF) {
        apr_bucket_free(buf);
        return rv;
    }
    filelength -= *len;

    /* The bucket for the rest of the file, allocated before the current one
     * is changed.
     */
    if (filelength > 0 && rv != APR_EOF) {
        b = apr_bucket_alloc(sizeof(*b), e->list);
        if (!b) {
            apr_bucket_free(buf);
            *len = 0;
            return APR_ENOMEM;
        }
    }

    /*
     * Change the current bucket to refer to what we read,
     * even if we read nothing because we hit EOF.
     */
    if (!apr_bucket_heap_make(e, buf, *len, apr_bucket_free)) {
        if (b) {
            apr_bucket_free(b);
        }
        apr_bucket_free(buf);
        *len = 0;
        return APR_ENOMEM;
    }

    /* If we have more to read from the file, then create another bucket */
    if (b) {
        /* for efficiency, we can just build a new apr_bucket struct
         * to wrap around the existing file bucket */
        b->start  = fileoffset + (*len);
        b->length = filelength;
        b->data   = a;
        b->type   = &apr_bucket_type_file;
        b->free   = apr_bucket_free;
        b->list   = e->list;
        APR_BUCKET_INSERT_AFTER(e, b);
    }
    else {
        file_bucket_destroy(a);
    }

    *str = buf;
    return rv;
}

APR_DECLARE(apr_bucket *) apr_bucket_file_make(apr_bucket *b, apr_file_t *fd,
                                               apr_off_t offset,
                                               apr_size_t len, apr_pool_t *p)
{
    apr_bucket_file *f;

    f = apr_bucket_alloc(sizeof(*f), b->list);
    if (!f) {
        return NULL;
    }
    f->fd = fd;
    f->readpool = p;
#if APR_HAS_MMAP
    f->can_mmap = 1;
#endif
    f->read_size = APR_BUCKET_BUFF_SIZE;

    b = apr_bucket_shared_make(b, f, offset, len);
    b->type = &apr_bucket_type_file;

    return b;
}

APR_DECLARE(apr_bucket *) apr_bucket_file_create(apr_file_t *fd,
                                                 apr_off_t offset,
                                                 apr_size_t len, apr_pool_t *p,
                                                 apr_bucket_alloc_t *list)
{
    apr_bucket *b = apr_bucket_alloc(sizeof(*b), list);

    if (!b) {
        return NULL;
    }
    APR_BUCKET_INIT(b);
    b->free = apr_bucket_free;
    b->list = list;
    if (!apr_bucket_file_make(b, fd, offset, len, p)) {
        apr_bucket_free(b);
        return NULL;
    }
    return b;
}

APR_DECLARE(apr_status_t) apr_bucket_file_enable_mmap(apr_bucket *e,
                                                      int enabled)
{
#if APR_HAS_MMAP
    apr_bucket_file *a = e->data;
    a->can_mmap = enabled;
    return APR_SUCCESS;
#else
    return APR_ENOTIMPL;
#endif /* APR_HAS_MMAP */
}

APR_DECLARE(apr_status_t) apr_bucket_file_set_buf_size(apr_bucket *e,
                                                       apr_size_t size)
{
    apr_bucket_file *a = e->data;

    if (size <= APR_BUCKET_BUFF_SIZE) {
        a->read_size = APR_BUCKET_BUFF_SIZE;
    }
    else {
        apr_size_t floor = apr_bucket_alloc_aligned_floor(e->list, size);
        a->read_size = (size < floor) ? size : floor;
    }

    return APR_SUCCESS;
}

static apr_status_t file_bucket_setaside(apr_bucket *b, apr_pool_t *reqpool)
{
    apr_bucket_file *a = b->data;
    apr_file_t *fd = NULL;
    apr_file_t *f = a->fd;
    apr_pool_t *curpool = apr_file_pool_get(f);

    if (apr_pool_is_ancestor(curpool, reqpool)) {
        return APR_SUCCESS;
    }

    /* If the file is shared/split accross multiple buckets, this bucket can't
     * take exclusive ownership with apr_file_setaside() (thus invalidating the
     * f->filedes), let's apr_file_dup() in this case instead.
     */
    if (a->refcount.refcount > 1) {
        apr_bucket_file *new;
        apr_status_t rv;

        new = apr_bucket_alloc(sizeof(*new), b->list);
        if (!new) {
            return APR_ENOMEM;
        }

        rv = apr_file_dup(&fd, f, reqpool);
        if (rv != APR_SUCCESS) {
            apr_bucket_free(new);
            return rv;
        }

        memcpy(new, a, sizeof(*new));
        new->refcount.refcount = 1;

        a->refcount.refcount--;
        a = b->data = new;
    }
    else {
        apr_file_setaside(&fd, f, reqpool);
    }
    a->fd = fd;
    a->readpool = reqpool;
    return APR_SUCCESS;
}

APR_DECLARE_DATA const apr_bucket_type_t apr_bucket_type_file = {
    "FILE", 5, APR_BUCKET_DATA,
    file_bucket_destroy,
    file_bucket_read,
    file_bucket_setaside,
    apr_bucket_shared_split,
    apr_bucket_shared_copy
};
