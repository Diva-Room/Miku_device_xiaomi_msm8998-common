/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Drop-in replacement for the legacy libion.so, backed by dma-buf heaps.
 *
 * Vendor blobs built for msm kernels allocate through libion from msm ION
 * heaps selected by a heap ID mask. Mainline kernels have no ION; this
 * library translates those requests to allocations from /dev/dma_heap.
 *
 * ION handles are not a thing with dma-buf heaps, so the handle based part
 * of the API uses the dma-buf fd itself as the handle.
 *
 * Blobs issuing the legacy ION ioctls themselves are served by ion_legacy.c.
 */

#define LOG_TAG "ion_dmaheap"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <log/log.h>

typedef int ion_user_handle_t;

#define DMA_HEAP_DIR "/dev/dma_heap"

/* msm ION heap IDs, matching the pre-GKI / 4.19 ABI expected by blobs */
#define ION_SYSTEM_HEAP_ID_GENERIC 0
#define ION_CONTIG_HEAP_ID_GENERIC 1
#define ION_SECURE_HEAP_ID 9
#define ION_QSECOM_TA_HEAP_ID 19
#define ION_CAMERA_HEAP_ID 20
#define ION_ADSP_HEAP_ID 22
#define ION_SYSTEM_HEAP_ID 25
#define ION_USER_CONTIG_HEAP_ID 26
#define ION_QSECOM_HEAP_ID 27
#define ION_AUDIO_HEAP_ID 28

#define ION_FLAG_CACHED 1U
/* Bit 31 of the flags; also the reserved bit of the heap ID mask. */
#define ION_FLAG_SECURE (1U << 31)

#define ION_HEAP_TYPE_SYSTEM 0
#define ION_HEAP_TYPE_DMA 4

#define MAX_HEAP_NAMES 5

struct ion_heap_data_abi {
    char name[32];
    uint32_t type;
    uint32_t heap_id;
    uint32_t reserved0;
    uint32_t reserved1;
    uint32_t reserved2;
};

struct heap_map {
    unsigned int mask;
    unsigned int heap_id;
    unsigned int type;
    const char* ion_name;
    bool advertise_query;
    const char* cached_names[MAX_HEAP_NAMES];
    const char* uncached_names[MAX_HEAP_NAMES];
};

/*
 * dma-buf heaps tried for each ION heap mask, in order from highest-priority
 * legacy MSM heap ID to generic fallbacks, mirroring kernel ion_compat.c.
 */
static const struct heap_map heap_maps[] = {
        {
                .mask = (1U << ION_QSECOM_HEAP_ID),
                .heap_id = ION_QSECOM_HEAP_ID,
                .type = ION_HEAP_TYPE_DMA,
                .ion_name = "qseecom",
                .advertise_query = true,
                .cached_names = {"qseecom", NULL},
                .uncached_names = {"qseecom", NULL},
        },
        {
                .mask = (1U << ION_USER_CONTIG_HEAP_ID),
                .heap_id = ION_USER_CONTIG_HEAP_ID,
                .type = ION_HEAP_TYPE_DMA,
                .ion_name = "user_contig",
                .advertise_query = true,
                .cached_names = {"default_cma_region", NULL},
                .uncached_names = {"default_cma_region", NULL},
        },
        {
                .mask = (1U << ION_SYSTEM_HEAP_ID) | (1U << ION_AUDIO_HEAP_ID) |
                        (1U << ION_SYSTEM_HEAP_ID_GENERIC),
                .heap_id = ION_SYSTEM_HEAP_ID,
                .type = ION_HEAP_TYPE_SYSTEM,
                .ion_name = "system",
                .advertise_query = true,
                .cached_names = {"system", NULL},
                .uncached_names = {"system-uncached", "system", NULL},
        },
        {
                .mask = (1U << ION_ADSP_HEAP_ID),
                .heap_id = ION_ADSP_HEAP_ID,
                .type = ION_HEAP_TYPE_DMA,
                .ion_name = "adsp",
                .advertise_query = true,
                .cached_names = {"adsp-region", "default_cma_region", "system", NULL},
                .uncached_names = {"adsp-region", "default_cma_region", "system-uncached", "system",
                                   NULL},
        },
        {
                .mask = (1U << ION_CAMERA_HEAP_ID),
                .heap_id = ION_CAMERA_HEAP_ID,
                .type = ION_HEAP_TYPE_DMA,
                .ion_name = "camera",
                .advertise_query = false,
                .cached_names = {"default_cma_region", "system", NULL},
                .uncached_names = {"default_cma_region", "system-uncached", "system", NULL},
        },
        {
                .mask = (1U << ION_QSECOM_TA_HEAP_ID),
                .heap_id = ION_QSECOM_TA_HEAP_ID,
                .type = ION_HEAP_TYPE_DMA,
                .ion_name = "qseecom_ta",
                .advertise_query = true,
                .cached_names = {"qseecom_ta", "qseecom", NULL},
                .uncached_names = {"qseecom_ta", "qseecom", NULL},
        },
        {
                .mask = (1U << ION_CONTIG_HEAP_ID_GENERIC),
                .heap_id = ION_CONTIG_HEAP_ID_GENERIC,
                .type = ION_HEAP_TYPE_DMA,
                .ion_name = "cma",
                .advertise_query = false,
                .cached_names = {"default_cma_region", NULL},
                .uncached_names = {"default_cma_region", NULL},
        },
};

static pthread_mutex_t g_handle_lock = PTHREAD_MUTEX_INITIALIZER;
static int* g_tracked_handles = NULL;
static size_t g_tracked_count = 0;
static size_t g_tracked_cap = 0;

static void track_handle_add(int handle) {
    if (handle <= 0) return;

    pthread_mutex_lock(&g_handle_lock);
    for (size_t i = 0; i < g_tracked_count; i++) {
        if (g_tracked_handles[i] == handle) {
            pthread_mutex_unlock(&g_handle_lock);
            return;
        }
    }
    if (g_tracked_count == g_tracked_cap) {
        size_t new_cap = g_tracked_cap ? g_tracked_cap * 2 : 64;
        int* grown = realloc(g_tracked_handles, new_cap * sizeof(*grown));
        if (grown != NULL) {
            g_tracked_handles = grown;
            g_tracked_cap = new_cap;
        }
    }
    if (g_tracked_count < g_tracked_cap) g_tracked_handles[g_tracked_count++] = handle;
    pthread_mutex_unlock(&g_handle_lock);
}

int ion_dmaheap_is_tracked_handle(int handle) {
    int found = 0;

    if (handle <= 0) return 0;

    pthread_mutex_lock(&g_handle_lock);
    for (size_t i = 0; i < g_tracked_count; i++) {
        if (g_tracked_handles[i] == handle) {
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_handle_lock);
    return found;
}

static int track_handle_remove(int handle) {
    int found = 0;

    if (handle <= 0) return 0;

    pthread_mutex_lock(&g_handle_lock);
    for (size_t i = 0; i < g_tracked_count; i++) {
        if (g_tracked_handles[i] == handle) {
            g_tracked_handles[i] = g_tracked_handles[--g_tracked_count];
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_handle_lock);
    return found;
}

int ion_open() {
    int fd = open(DMA_HEAP_DIR, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) ALOGE("open %s failed: %s", DMA_HEAP_DIR, strerror(errno));

    return fd;
}

int ion_close(int fd) {
    int ret = close(fd);
    if (ret < 0) return -errno;
    return ret;
}

static int alloc_from_heap(int fd, const char* name, size_t len, int* handle_fd) {
    struct dma_heap_allocation_data data = {
            .len = len,
            .fd_flags = O_RDWR | O_CLOEXEC,
    };
    int heap_fd, ret;

    heap_fd = openat(fd, name, O_RDONLY | O_CLOEXEC);
    if (heap_fd < 0) return -errno;

    ret = ioctl(heap_fd, DMA_HEAP_IOCTL_ALLOC, &data);
    ret = ret < 0 ? -errno : 0;
    close(heap_fd);
    if (ret < 0) return ret;

    *handle_fd = data.fd;
    return 0;
}

int ion_alloc_fd(int fd, size_t len, size_t align, unsigned int heap_mask, unsigned int flags,
                 int* handle_fd) {
    const unsigned int sec_bit = 1U << ION_SECURE_HEAP_ID;
    bool cached = !!(flags & ION_FLAG_CACHED);
    int ret = -ENODEV;
    size_t i, j;

    (void)align; /* dma-buf heaps align allocations by themselves */

    if (handle_fd == NULL || len == 0) return -EINVAL;

    if ((flags & ION_FLAG_SECURE) || ((heap_mask & sec_bit) && !(heap_mask & ~sec_bit))) {
        ALOGE("secure allocations are not supported (heap_mask 0x%x, flags 0x%x)", heap_mask,
              flags);
        return -EOPNOTSUPP;
    }

    /* ION tries the heaps of the mask in order of descending ID. */
    for (i = 0; i < sizeof(heap_maps) / sizeof(heap_maps[0]); i++) {
        const char* const* names;

        if (!(heap_mask & heap_maps[i].mask)) continue;

        names = cached ? heap_maps[i].cached_names : heap_maps[i].uncached_names;
        for (j = 0; j < MAX_HEAP_NAMES && names[j]; j++) {
            ret = alloc_from_heap(fd, names[j], len, handle_fd);
            if (ret == 0) {
                return 0;
            }
            if (ret != -ENOENT && ret != -EACCES)
                ALOGE("allocating %zu bytes from %s failed: %s", len, names[j], strerror(-ret));
        }
    }

    ALOGE("no dma-buf heap could satisfy heap_mask 0x%x, flags 0x%x, len %zu: %s", heap_mask,
          flags, len, strerror(-ret));
    return ret;
}

int ion_alloc(int fd, size_t len, size_t align, unsigned int heap_mask, unsigned int flags,
              ion_user_handle_t* handle) {
    int ret;

    if (handle == NULL) return -EINVAL;

    ret = ion_alloc_fd(fd, len, align, heap_mask, flags, handle);
    if (ret == 0) track_handle_add(*handle);
    return ret;
}

int ion_free(int fd, ion_user_handle_t handle) {
    (void)fd;

    /* Handle 0 is invalid in ION; reject stale or untracked handles safely. */
    if (!track_handle_remove(handle)) return -EINVAL;

    return ion_close(handle);
}

int ion_share(int fd, ion_user_handle_t handle, int* share_fd) {
    (void)fd;

    if (share_fd == NULL || !ion_dmaheap_is_tracked_handle(handle)) return -EINVAL;

    *share_fd = fcntl(handle, F_DUPFD_CLOEXEC, 0);
    if (*share_fd < 0) return -errno;
    return 0;
}

int ion_import(int fd, int share_fd, ion_user_handle_t* handle) {
    (void)fd;

    if (handle == NULL || share_fd < 0) return -EINVAL;

    *handle = fcntl(share_fd, F_DUPFD_CLOEXEC, 0);
    if (*handle < 0) return -errno;
    track_handle_add(*handle);
    return 0;
}

int ion_map(int fd, ion_user_handle_t handle, size_t length, int prot, int flags, off_t offset,
            unsigned char** ptr, int* map_fd) {
    unsigned char* tmp_ptr;
    int ret;

    if (map_fd == NULL || ptr == NULL) return -EINVAL;

    ret = ion_share(fd, handle, map_fd);
    if (ret < 0) return ret;

    tmp_ptr = mmap(NULL, length, prot, flags, *map_fd, offset);
    if (tmp_ptr == MAP_FAILED) {
        ret = -errno;
        ALOGE("mmap failed: %s", strerror(-ret));
        close(*map_fd);
        *map_fd = -1;
        return ret;
    }

    *ptr = tmp_ptr;
    return 0;
}

int ion_sync_fd(int fd, int handle_fd) {
    struct dma_buf_sync sync = {
            .flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_RW,
    };

    (void)fd;

    if (handle_fd <= 0) return -EINVAL;

    if (ioctl(handle_fd, DMA_BUF_IOCTL_SYNC, &sync) < 0) return -errno;

    sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_RW;
    if (ioctl(handle_fd, DMA_BUF_IOCTL_SYNC, &sync) < 0) return -errno;

    return 0;
}

int ion_query_heap_cnt(int fd, int* cnt) {
    int total = 0;

    if (fd < 0 || cnt == NULL) return -EINVAL;

    for (size_t i = 0; i < sizeof(heap_maps) / sizeof(heap_maps[0]); i++) {
        if (!heap_maps[i].advertise_query || !heap_maps[i].cached_names[0]) continue;
        if (faccessat(fd, heap_maps[i].cached_names[0], R_OK, 0) == 0) total++;
    }

    *cnt = total;
    return 0;
}

int ion_query_get_heaps(int fd, int cnt, void* buffers) {
    struct ion_heap_data_abi* out = buffers;
    int copied = 0;

    if (fd < 0 || cnt < 0 || (cnt > 0 && out == NULL)) return -EINVAL;

    for (size_t i = 0; i < sizeof(heap_maps) / sizeof(heap_maps[0]) && copied < cnt; i++) {
        struct ion_heap_data_abi* item;

        if (!heap_maps[i].advertise_query || !heap_maps[i].cached_names[0]) continue;
        if (faccessat(fd, heap_maps[i].cached_names[0], R_OK, 0) != 0) continue;

        item = &out[copied++];
        memset(item, 0, sizeof(*item));
        strlcpy(item->name, heap_maps[i].ion_name, sizeof(item->name));
        item->type = heap_maps[i].type;
        item->heap_id = heap_maps[i].heap_id;
    }

    return 0;
}

int ion_is_legacy(int fd) {
    (void)fd;

    /* Clients only use the handle based API on legacy ION. */
    return 1;
}

int ion_is_using_modular_heaps(int fd) {
    (void)fd;

    return 0;
}
