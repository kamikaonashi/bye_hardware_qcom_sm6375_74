/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

/* The old libion API on top of the DMA-BUF heaps, for blobs that still need it */

#include <BufferAllocator/BufferAllocator.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <sys/ioctl.h>
#include <log/log.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cerrno>
#include <mutex>
#include <string>
#include <vector>

#undef LOG_TAG
#define LOG_TAG "ion_compat"

namespace {

constexpr unsigned int Bit(unsigned int nr) { return 1u << nr; }

/* msm_ion_ids.h (5.4 and 6.1 agree; AUDIO_CARVEOUT is 5.4 only) */
constexpr unsigned int kQsecomTa = Bit(1);
constexpr unsigned int kCamera = Bit(2);
constexpr unsigned int kDisplay = Bit(3);
constexpr unsigned int kAdsp = Bit(4);
constexpr unsigned int kAudioMl = Bit(5);
constexpr unsigned int kUserContig = Bit(6);
constexpr unsigned int kQsecom = Bit(7);
constexpr unsigned int kAudio = Bit(8);
constexpr unsigned int kAudioCarveout = Bit(17);

/* ion.h / msm_ion.h flags */
constexpr unsigned int kFlagCached = Bit(0);
constexpr unsigned int kFlagCpBitstream = Bit(18);
constexpr unsigned int kFlagCpPixel = Bit(19);
constexpr unsigned int kFlagCpNonPixel = Bit(20);
constexpr unsigned int kFlagCpCamera = Bit(21);
constexpr unsigned int kFlagCpSecDisplay = Bit(25);
constexpr unsigned int kFlagCpCameraPreview = Bit(27);
constexpr unsigned int kFlagCpCdsp = Bit(29);
constexpr unsigned int kFlagSecure = Bit(31);

BufferAllocator& Allocator() {
    static BufferAllocator allocator;
    return allocator;
}

const char* SystemHeap(unsigned int flags) {
    return (flags & kFlagCached) ? "qcom,system" : "qcom,system-uncached";
}

/* Heaps to try, most specific first. */
std::vector<std::string> HeapsFor(unsigned int mask, unsigned int flags) {
    if (flags & kFlagSecure) {
        if (flags & (kFlagCpPixel | kFlagCpSecDisplay | kFlagCpCameraPreview))
            return {"qcom,secure-pixel"};
        if (flags & kFlagCpCdsp) return {"qcom,secure-cdsp"};
        if (flags & (kFlagCpNonPixel | kFlagCpCamera | kFlagCpBitstream))
            return {"qcom,secure-non-pixel"};
        return {"qcom,secure-non-pixel", "qcom,secure-pixel"};
    }
    if (mask & kQsecom) return {"qcom,qseecom", SystemHeap(flags)};
    if (mask & kQsecomTa) return {"qcom,qseecom-ta", "qcom,qseecom", SystemHeap(flags)};
    if (mask & kAdsp) return {"qcom,adsp", SystemHeap(flags)};
    if (mask & kDisplay) return {"qcom,display", SystemHeap(flags)};
    /* The audio CMA pool is uncached; the ADSP reads it without cache maintenance. */
    if (mask & (kAudio | kAudioMl | kAudioCarveout | kUserContig))
        return {"audio", "qcom,system-uncached"};
    (void)kCamera;
    return {SystemHeap(flags), "system"};
}

}  // namespace

extern "C" {

typedef int ion_user_handle_t;

int ion_open() {
    /* Callers only pass this fd back to us; keep it a real, closable fd. */
    int fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    return fd < 0 ? -errno : fd;
}

int ion_close(int fd) {
    return close(fd) ? -errno : 0;
}

int ion_alloc_fd(int /*fd*/, size_t len, size_t align, unsigned int heap_mask,
                 unsigned int flags, int* handle_fd) {
    if (!handle_fd) return -EINVAL;
    for (const std::string& heap : HeapsFor(heap_mask, flags)) {
        int fd = Allocator().Alloc(heap, len, 0, align);
        if (fd >= 0) {
            *handle_fd = fd;
            return 0;
        }
        ALOGW("alloc %zu from %s (mask 0x%x flags 0x%x) failed: %d", len, heap.c_str(),
              heap_mask, flags, fd);
    }
    return -ENOMEM;
}

/* Legacy handle API: the handle is the dma-buf fd itself. */
int ion_alloc(int fd, size_t len, size_t align, unsigned int heap_mask, unsigned int flags,
              ion_user_handle_t* handle) {
    return ion_alloc_fd(fd, len, align, heap_mask, flags, handle);
}

int ion_free(int /*fd*/, ion_user_handle_t handle) {
    return close(handle) ? -errno : 0;
}

int ion_share(int /*fd*/, ion_user_handle_t handle, int* share_fd) {
    if (!share_fd) return -EINVAL;
    int ret = dup(handle);
    if (ret < 0) return -errno;
    *share_fd = ret;
    return 0;
}

int ion_import(int /*fd*/, int share_fd, ion_user_handle_t* handle) {
    if (!handle) return -EINVAL;
    int ret = dup(share_fd);
    if (ret < 0) return -errno;
    *handle = ret;
    return 0;
}

int ion_map(int /*fd*/, ion_user_handle_t handle, size_t length, int prot, int flags,
            off_t offset, unsigned char** ptr, int* map_fd) {
    if (!ptr || !map_fd) return -EINVAL;
    int mfd = dup(handle);
    if (mfd < 0) return -errno;
    void* p = mmap(nullptr, length, prot, flags, mfd, offset);
    if (p == MAP_FAILED) {
        int err = -errno;
        close(mfd);
        return err;
    }
    *ptr = static_cast<unsigned char*>(p);
    *map_fd = mfd;
    return 0;
}

int ion_sync_fd(int /*fd*/, int handle_fd) {
    /*
     * ION_IOC_SYNC flushed the whole buffer for the device. The 5.4 blobs
     * (libgsl, gralloc, camera) rely on it after CPU writes; on DMA-BUF the
     * same is a CPU access window: START invalidates, END cleans the caches.
     */
    struct dma_buf_sync sync = {.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_RW};
    if (ioctl(handle_fd, DMA_BUF_IOCTL_SYNC, &sync) < 0) {
        int err = errno;
        ALOGE("ion_sync_fd(%d): sync start failed: %d", handle_fd, err);
        return -err;
    }
    sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_RW;
    if (ioctl(handle_fd, DMA_BUF_IOCTL_SYNC, &sync) < 0) {
        int err = errno;
        ALOGE("ion_sync_fd(%d): sync end failed: %d", handle_fd, err);
        return -err;
    }
    return 0;
}

int ion_query_heap_cnt(int /*fd*/, int* cnt) {
    if (!cnt) return -EINVAL;
    *cnt = 0;
    return 0;
}

int ion_query_get_heaps(int /*fd*/, int /*cnt*/, void* /*buffers*/) {
    return 0;
}

int ion_is_legacy(int /*fd*/) {
    return 0;
}

int ion_is_using_modular_heaps(int /*fd*/) {
    return 1;
}

}  // extern "C"
