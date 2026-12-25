/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Emulation of the legacy (pre-4.12) ION ioctl ABI on /dev/ion, for blobs
 * that open the device and issue the ioctls themselves instead of using
 * libion.
 *
 * Such blobs get their open() (or FORTIFY's __open_2()) and ioctl() imports
 * renamed to ion_legacy_open() (or ion_legacy_open_2()) and
 * ion_legacy_ioctl() at extraction. Opening /dev/ion then yields an fd of
 * /dev/dma_heap, and ION ioctls on it are served by the libion API of this
 * library. Everything else is passed through.
 */

#define LOG_TAG "ion_dmaheap"

#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>

#include <log/log.h>

typedef int ion_user_handle_t;

int ion_open();
int ion_alloc_fd(int fd, size_t len, size_t align, unsigned int heap_mask, unsigned int flags,
                 int* handle_fd);
int ion_alloc(int fd, size_t len, size_t align, unsigned int heap_mask, unsigned int flags,
              ion_user_handle_t* handle);
int ion_free(int fd, ion_user_handle_t handle);
int ion_share(int fd, ion_user_handle_t handle, int* share_fd);
int ion_import(int fd, int share_fd, ion_user_handle_t* handle);
int ion_sync_fd(int fd, int handle_fd);
int ion_query_heap_cnt(int fd, int* cnt);
int ion_query_get_heaps(int fd, int cnt, void* buffers);
int ion_dmaheap_is_tracked_handle(int handle);

/* From bionic's FORTIFY headers, which are not always included */
int __open_2(const char* path, int flags);

#define ION_DEV "/dev/ion"
#define DMA_HEAP_DIR "/dev/dma_heap"

#define ION_IOC_MAGIC 'I'
#define ION_IOC_MSM_MAGIC 'M'

struct ion_legacy_allocation_data {
    size_t len;
    size_t align;
    unsigned int heap_id_mask;
    unsigned int flags;
    ion_user_handle_t handle;
};

struct ion_legacy_fd_data {
    ion_user_handle_t handle;
    int fd;
};

struct ion_legacy_handle_data {
    ion_user_handle_t handle;
};

struct ion_legacy_custom_data {
    unsigned int cmd;
    unsigned long arg;
};

struct ion_legacy_flush_data {
    ion_user_handle_t handle;
    int fd;
    void* vaddr;
    unsigned int offset;
    unsigned int length;
};

struct ion_new_allocation_data {
    uint64_t len;
    uint32_t heap_id_mask;
    uint32_t flags;
    uint32_t fd;
    uint32_t unused;
};

struct ion_heap_query_abi {
    uint32_t cnt;
    uint32_t reserved0;
    uint64_t heaps;
    uint32_t reserved1;
    uint32_t reserved2;
};

#define ION_LEGACY_IOC_ALLOC _IOWR(ION_IOC_MAGIC, 0, struct ion_legacy_allocation_data)
#define ION_LEGACY_IOC_NEW_ALLOC _IOWR(ION_IOC_MAGIC, 0, struct ion_new_allocation_data)
#define ION_LEGACY_IOC_FREE _IOWR(ION_IOC_MAGIC, 1, struct ion_legacy_handle_data)
#define ION_LEGACY_IOC_MAP _IOWR(ION_IOC_MAGIC, 2, struct ion_legacy_fd_data)
#define ION_LEGACY_IOC_SHARE _IOWR(ION_IOC_MAGIC, 4, struct ion_legacy_fd_data)
#define ION_LEGACY_IOC_IMPORT _IOWR(ION_IOC_MAGIC, 5, struct ion_legacy_fd_data)
#define ION_LEGACY_IOC_CUSTOM _IOWR(ION_IOC_MAGIC, 6, struct ion_legacy_custom_data)
#define ION_LEGACY_IOC_SYNC _IOWR(ION_IOC_MAGIC, 7, struct ion_legacy_fd_data)
#define ION_LEGACY_IOC_HEAP_QUERY _IOWR(ION_IOC_MAGIC, 8, struct ion_heap_query_abi)
#define ION_LEGACY_IOC_ABI_VERSION _IOR(ION_IOC_MAGIC, 9, uint32_t)

#define ION_LEGACY_IOC_CLEAN_CACHES _IOWR(ION_IOC_MSM_MAGIC, 0, struct ion_legacy_flush_data)
#define ION_LEGACY_IOC_INV_CACHES _IOWR(ION_IOC_MSM_MAGIC, 1, struct ion_legacy_flush_data)
#define ION_LEGACY_IOC_CLEAN_INV_CACHES _IOWR(ION_IOC_MSM_MAGIC, 2, struct ion_legacy_flush_data)

int ion_legacy_open(const char* path, int flags, ...) {
    mode_t mode = 0;

    if ((flags & O_CREAT) || ((flags & O_TMPFILE) == O_TMPFILE)) {
        va_list ap;

        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }

    if (path && !strcmp(path, ION_DEV)) return ion_open();

    return open(path, flags, mode);
}

int ion_legacy_open_2(const char* path, int flags) {
    if (path && !strcmp(path, ION_DEV)) return ion_open();

    return __open_2(path, flags);
}

/* Whether fd is /dev/dma_heap, as returned by ion_open() */
static int is_ion_fd(int fd) {
    struct stat fd_st, dir_st;

    if (fstat(fd, &fd_st) < 0 || !S_ISDIR(fd_st.st_mode)) return 0;
    if (stat(DMA_HEAP_DIR, &dir_st) < 0) return 0;

    return fd_st.st_dev == dir_st.st_dev && fd_st.st_ino == dir_st.st_ino;
}

static int ion_legacy_cache_op(int fd, unsigned int cmd, struct ion_legacy_flush_data* data) {
    struct dma_buf_sync sync;
    int target_fd;

    if (data == NULL) return -EFAULT;

    if (data->handle > 0 && (ion_dmaheap_is_tracked_handle(data->handle) || data->fd <= 0))
        target_fd = data->handle;
    else
        target_fd = data->fd;

    if (target_fd <= 0) return -EINVAL;

    switch (cmd) {
        case ION_LEGACY_IOC_CLEAN_CACHES:
            sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_RW;
            return (ioctl(target_fd, DMA_BUF_IOCTL_SYNC, &sync) < 0) ? -errno : 0;
        case ION_LEGACY_IOC_INV_CACHES:
            sync.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_RW;
            return (ioctl(target_fd, DMA_BUF_IOCTL_SYNC, &sync) < 0) ? -errno : 0;
        case ION_LEGACY_IOC_CLEAN_INV_CACHES:
            return ion_sync_fd(fd, target_fd);
        default:
            ALOGE("unsupported MSM ION cache cmd 0x%x", cmd);
            return -ENOTTY;
    }
}

static int ion_legacy_ioctl_impl(int fd, int request, void* arg) {
    switch ((unsigned int)request) {
        case ION_LEGACY_IOC_ALLOC: {
            struct ion_legacy_allocation_data* data = arg;

            return ion_alloc(fd, data->len, data->align, data->heap_id_mask, data->flags,
                             &data->handle);
        }
        case ION_LEGACY_IOC_NEW_ALLOC: {
            struct ion_new_allocation_data* data = arg;
            int out_fd = -1;
            int ret;

            if (data->len == 0 || data->len > SIZE_MAX) return -EINVAL;

            ret = ion_alloc_fd(fd, (size_t)data->len, 0, data->heap_id_mask, data->flags, &out_fd);
            if (ret == 0) data->fd = (uint32_t)out_fd;
            return ret;
        }
        case ION_LEGACY_IOC_FREE: {
            struct ion_legacy_handle_data* data = arg;

            return ion_free(fd, data->handle);
        }
        case ION_LEGACY_IOC_MAP:
        case ION_LEGACY_IOC_SHARE: {
            struct ion_legacy_fd_data* data = arg;

            return ion_share(fd, data->handle, &data->fd);
        }
        case ION_LEGACY_IOC_IMPORT: {
            struct ion_legacy_fd_data* data = arg;

            return ion_import(fd, data->fd, &data->handle);
        }
        case ION_LEGACY_IOC_SYNC: {
            struct ion_legacy_fd_data* data = arg;

            return ion_sync_fd(fd, data->fd);
        }
        case ION_LEGACY_IOC_HEAP_QUERY: {
            struct ion_heap_query_abi* query = arg;
            void* heaps = (void*)(uintptr_t)query->heaps;
            int avail = 0;
            int to_copy, ret;

            ret = ion_query_heap_cnt(fd, &avail);
            if (ret < 0) return ret;

            if (heaps == NULL) {
                query->cnt = (uint32_t)avail;
                return 0;
            }

            to_copy = (avail < 0 || query->cnt < (uint32_t)avail) ? (int)query->cnt : avail;
            ret = ion_query_get_heaps(fd, to_copy, heaps);
            if (ret < 0) return ret;

            query->cnt = (uint32_t)to_copy;
            return 0;
        }
        case ION_LEGACY_IOC_ABI_VERSION: {
            uint32_t* version = arg;

            *version = 1;
            return 0;
        }
        case ION_LEGACY_IOC_CUSTOM: {
            struct ion_legacy_custom_data* custom = arg;

            return ion_legacy_cache_op(fd, custom->cmd,
                                       (struct ion_legacy_flush_data*)(uintptr_t)custom->arg);
        }
        case ION_LEGACY_IOC_CLEAN_CACHES:
        case ION_LEGACY_IOC_INV_CACHES:
        case ION_LEGACY_IOC_CLEAN_INV_CACHES:
            return ion_legacy_cache_op(fd, (unsigned int)request, arg);
        default:
            ALOGE("unsupported ION ioctl 0x%x", (unsigned int)request);
            return -ENOTTY;
    }
}

int ion_legacy_ioctl(int fd, int request, ...) {
    va_list ap;
    void* arg;
    int ret;

    va_start(ap, request);
    arg = va_arg(ap, void*);
    va_end(ap);

    unsigned int type = _IOC_TYPE((unsigned int)request);

    if ((type != ION_IOC_MAGIC && type != ION_IOC_MSM_MAGIC) || !is_ion_fd(fd))
        return ioctl(fd, request, arg);

    if (arg == NULL) {
        errno = EFAULT;
        return -1;
    }

    ret = ion_legacy_ioctl_impl(fd, request, arg);
    if (ret < 0) {
        errno = -ret;
        return -1;
    }

    return 0;
}
