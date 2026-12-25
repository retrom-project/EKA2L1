// SPDX-License-Identifier: GPL-3.0-or-later
#include <common/virtualmem.h>
#include <common/virtualmem_web.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <vector>

namespace eka2l1::common {
    namespace {
        constexpr std::size_t kWebPageSize = 4096;

        struct web_mapping {
            std::size_t size = 0;
            std::vector<std::uint8_t> initialized_pages;
            std::size_t initialized_bytes = 0;
            bool is_file = false;
        };

        std::mutex g_mappings_mutex;
        std::map<std::uintptr_t, web_mapping> g_mappings;
        std::atomic<std::size_t> g_reserved_bytes{ 0 };
        std::atomic<std::size_t> g_committed_bytes{ 0 };

        std::size_t align_up_page(const std::size_t size) {
            return (size + kWebPageSize - 1) & ~(kWebPageSize - 1);
        }

        // Caller holds g_mappings_mutex.
        std::map<std::uintptr_t, web_mapping>::iterator find_containing(void *ptr, const std::size_t size) {
            if (!ptr || size == 0) {
                return g_mappings.end();
            }
            const auto addr = reinterpret_cast<std::uintptr_t>(ptr);
            auto it = g_mappings.upper_bound(addr);
            if (it == g_mappings.begin()) {
                return g_mappings.end();
            }
            --it;
            if (addr < it->first) {
                return g_mappings.end();
            }
            const std::size_t offset = static_cast<std::size_t>(addr - it->first);
            if (offset > it->second.size || size > (it->second.size - offset)) {
                return g_mappings.end();
            }
            return it;
        }
    }

    int get_host_page_size() {
        return static_cast<int>(kWebPageSize);
    }

    void *map_memory(const std::size_t size) {
        if (size == 0) {
            return nullptr;
        }
        const std::size_t rounded = align_up_page(size);
        void *result = nullptr;
        if (posix_memalign(&result, kWebPageSize, rounded) != 0 || !result) {
            return nullptr;
        }
        try {
            std::lock_guard<std::mutex> lock(g_mappings_mutex);
            web_mapping entry;
            entry.size = rounded;
            entry.initialized_pages.assign(rounded / kWebPageSize, 0);
            g_mappings.emplace(reinterpret_cast<std::uintptr_t>(result), std::move(entry));
            g_reserved_bytes.fetch_add(rounded, std::memory_order_relaxed);
        } catch (...) {
            std::free(result);
            throw;
        }
        return result;
    }

    bool unmap_memory(void *ptr, const std::size_t /*size*/) {
        if (!ptr) {
            return false;
        }
        std::lock_guard<std::mutex> lock(g_mappings_mutex);
        auto it = g_mappings.find(reinterpret_cast<std::uintptr_t>(ptr));
        if (it == g_mappings.end()) {
            return false;
        }
        g_committed_bytes.fetch_sub(it->second.initialized_bytes, std::memory_order_relaxed);
        g_reserved_bytes.fetch_sub(it->second.size, std::memory_order_relaxed);
        g_mappings.erase(it);
        std::free(ptr);
        return true;
    }

    bool commit(void *ptr, const std::size_t size, const prot /*commit_prot*/) {
        std::lock_guard<std::mutex> lock(g_mappings_mutex);
        auto it = find_containing(ptr, size);
        if (it == g_mappings.end()) {
            return false;
        }
        const std::size_t offset = static_cast<std::size_t>(reinterpret_cast<std::uintptr_t>(ptr) - it->first);
        const std::size_t first_page = offset / kWebPageSize;
        const std::size_t last_page = (offset + size + kWebPageSize - 1) / kWebPageSize;
        for (std::size_t page = first_page; page < last_page; ++page) {
            if (it->second.initialized_pages[page]) {
                continue;
            }
            std::memset(reinterpret_cast<void *>(it->first + page * kWebPageSize), 0, kWebPageSize);
            it->second.initialized_pages[page] = 1;
            it->second.initialized_bytes += kWebPageSize;
            g_committed_bytes.fetch_add(kWebPageSize, std::memory_order_relaxed);
        }
        return true;
    }

    bool decommit(void *ptr, const std::size_t size) {
        std::lock_guard<std::mutex> lock(g_mappings_mutex);
        return find_containing(ptr, size) != g_mappings.end();
    }

    bool change_protection(void *ptr, const std::size_t size, const prot /*new_prot*/) {
        return decommit(ptr, size);
    }

    bool is_memory_wx_exclusive() {
        return true;
    }

    void *align_address_to_host_page(void *original) {
        return reinterpret_cast<void *>(reinterpret_cast<std::uintptr_t>(original) & ~(kWebPageSize - 1));
    }

    void *map_file(const host_path &path, const prot perm, const std::size_t requested_size, const bool /*is_private*/) {
        if (perm != prot_read && perm != prot_read_write) {
            return nullptr;
        }
        FILE *file = std::fopen(path.utf8().c_str(), "rb");
        if (!file) {
            return nullptr;
        }
        if (std::fseek(file, 0, SEEK_END) != 0) {
            std::fclose(file);
            return nullptr;
        }
        const long file_length = std::ftell(file);
        if (file_length <= 0) {
            std::fclose(file);
            return nullptr;
        }
        const auto available = static_cast<std::size_t>(file_length);
        if (requested_size != 0 && requested_size > available) {
            std::fclose(file);
            return nullptr;
        }
        const std::size_t map_size = requested_size != 0 ? requested_size : available;
        std::rewind(file);

        void *result = map_memory(map_size);
        if (!result || !commit(result, map_size, perm) || std::fread(result, 1, map_size, file) != map_size) {
            if (result) {
                unmap_memory(result, map_size);
            }
            std::fclose(file);
            return nullptr;
        }
        std::fclose(file);

        {
            std::lock_guard<std::mutex> lock(g_mappings_mutex);
            auto it = g_mappings.find(reinterpret_cast<std::uintptr_t>(result));
            if (it != g_mappings.end()) {
                it->second.is_file = true;
            }
        }
        return result;
    }

    bool unmap_file(void *ptr) {
        if (!ptr) {
            return false;
        }
        std::lock_guard<std::mutex> lock(g_mappings_mutex);
        auto it = g_mappings.find(reinterpret_cast<std::uintptr_t>(ptr));
        if (it == g_mappings.end() || !it->second.is_file) {
            return false;
        }
        g_committed_bytes.fetch_sub(it->second.initialized_bytes, std::memory_order_relaxed);
        g_reserved_bytes.fetch_sub(it->second.size, std::memory_order_relaxed);
        g_mappings.erase(it);
        std::free(ptr);
        return true;
    }

    web_memory_usage get_web_memory_usage() {
        return {
            g_reserved_bytes.load(std::memory_order_relaxed),
            g_committed_bytes.load(std::memory_order_relaxed)
        };
    }
}
