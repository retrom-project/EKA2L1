// SPDX-License-Identifier: GPL-3.0-or-later
// Generic read-only content file backend for WasmFS (content-read-v1 protocol).
// The host supplies file metadata and services bounded 256 KiB reads asynchronously
// via SharedArrayBuffer + Atomics; the core knows nothing about URLs or caching.
#include <common/fileutils.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <climits>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>

#include <emscripten.h>
#include <emscripten/threading.h>
#include <emscripten/wasmfs.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "memory_backend.h"
#include "wasmfs.h"

namespace {
    constexpr size_t kBlockBytes = 256 * 1024;
    // content-read-v1: 16 little-endian i32 controls followed by one 256 KiB payload slot.
    // 0 state (idle/requested/ok/closed=0/1/2/4), 1 version, 2 sequence,
    // 4 result length, 6 closed, 7 length, 9 file ID, 10/11 offset low/high.
    struct ReadSlot {
        std::atomic<int32_t> control[16]{};
        uint8_t bytes[kBlockBytes]{};
    };
    static_assert(sizeof(std::atomic<int32_t>) == 4, "content-read-v1 word size");
    static_assert(sizeof(off_t) == 8, "64-bit off_t required");

    ReadSlot g_slot;
    std::mutex g_read_mutex;

    class ContentFile : public wasmfs::DataFile {
        int32_t id_;
        off_t size_;

        int open(wasmfs::oflags_t flags) override {
            return (flags & O_ACCMODE) == O_RDONLY ? 0 : -EROFS;
        }
        int close() override { return 0; }
        int flush() override { return 0; }
        off_t getSize() override { return size_; }
        int setSize(off_t) override { return -EROFS; }
        ssize_t write(const uint8_t *, size_t, off_t) override { return -EROFS; }

        ssize_t read(uint8_t *out, size_t length, off_t offset) override {
            if (offset < 0) {
                return -EINVAL;
            }
            if (offset >= size_) {
                return 0;
            }
            if (emscripten_is_main_browser_thread()) {
                return -EIO;
            }
            length = std::min(length, static_cast<size_t>(size_ - offset));
            std::lock_guard<std::mutex> lock(g_read_mutex);
            size_t done = 0;
            while (done < length) {
                if (g_slot.control[6].load() || g_slot.control[0].load() != 0) {
                    return -EIO;
                }
                const size_t count = std::min(kBlockBytes, length - done);
                const uint64_t at = static_cast<uint64_t>(offset) + done;
                g_slot.control[2].fetch_add(1);
                g_slot.control[4].store(0);
                g_slot.control[7].store(static_cast<int32_t>(count));
                g_slot.control[9].store(id_);
                g_slot.control[10].store(static_cast<int32_t>(at));
                g_slot.control[11].store(static_cast<int32_t>(at >> 32));
                // Atomically claim the idle slot so a concurrent close() writing closedState (4)
                // can never be overwritten back to 1 and deadlock emscripten_futex_wait().
                int32_t expected_idle = 0;
                if (g_slot.control[6].load() || !g_slot.control[0].compare_exchange_strong(expected_idle, 1)) {
                    return -EIO;
                }
                emscripten_futex_wake(&g_slot.control[0], INT_MAX);
                while (g_slot.control[0].load() == 1 && !g_slot.control[6].load()) {
                    emscripten_futex_wait(&g_slot.control[0], 1, INFINITY);
                }
                if (g_slot.control[6].load() || g_slot.control[0].load() != 2
                    || g_slot.control[4].load() != static_cast<int32_t>(count)) {
                    return -EIO;
                }
                std::memcpy(out + done, g_slot.bytes, count);
                int32_t expected = 2;
                if (!g_slot.control[0].compare_exchange_strong(expected, 0)) {
                    return -EIO;
                }
                emscripten_futex_wake(&g_slot.control[0], INT_MAX);
                done += count;
            }
            return static_cast<ssize_t>(done);
        }

    public:
        ContentFile(mode_t mode, wasmfs::backend_t backend, int32_t file_id, off_t file_size)
            : DataFile(mode, backend)
            , id_(file_id)
            , size_(file_size) {}
    };

    class ContentBackend : public wasmfs::Backend {
    public:
        int32_t next_id = 0;
        off_t next_size = 0;

        std::shared_ptr<wasmfs::DataFile> createFile(mode_t mode) override {
            return std::make_shared<ContentFile>(mode, this, next_id, next_size);
        }
        std::shared_ptr<wasmfs::Directory> createDirectory(mode_t mode) override {
            return std::make_shared<wasmfs::MemoryDirectory>(mode, this);
        }
        std::shared_ptr<wasmfs::Symlink> createSymlink(std::string target) override {
            return std::make_shared<wasmfs::MemorySymlink>(std::move(target), this);
        }
    };

    ContentBackend *g_backend = nullptr;
}

extern "C" {
    EMSCRIPTEN_KEEPALIVE void *eka2l1_web_get_content_read_slot() {
        g_slot.control[1].store(1);
        return &g_slot;
    }

    EMSCRIPTEN_KEEPALIVE int eka2l1_web_register_content_file(const char *path, int32_t id, double size) {
        if (!path || path[0] != '/' || id < 0 || !std::isfinite(size) || size < 0
            || size > 9007199254740991.0 || std::floor(size) != size) {
            return -EINVAL;
        }
        if (!g_backend) {
            auto owned = std::make_unique<ContentBackend>();
            g_backend = owned.get();
            wasmfs::wasmFS.addBackend(std::move(owned));
        }
        std::string name(path);
        for (size_t pos = name.find('/', 1); pos != std::string::npos; pos = name.find('/', pos + 1)) {
            if (::mkdir(name.substr(0, pos).c_str(), 0777) != 0 && errno != EEXIST) {
                return -errno;
            }
        }
        g_backend->next_id = id;
        g_backend->next_size = static_cast<off_t>(size);
        const int fd = wasmfs_create_file(path, 0444, reinterpret_cast<backend_t>(g_backend));
        if (fd < 0) {
            return -errno;
        }
        eka2l1::common::invalidate_folded_directory_indexes();
        return ::close(fd);
    }
}
