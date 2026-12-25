/*
 * Copyright (c) 2026 EKA2L1 Team.
 *
 * This file is part of EKA2L1 project.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 */
#pragma once

#include <common/path_types.h>
#include <common/platform.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace eka2l1 {
    enum class rofs_archive_format : std::uint8_t {
        rpkg_v1,
        rpkg_v2,
        pkzip
    };

    struct rpkg_entry_record {
        std::uint64_t data_offset = 0;        // RPKG: payload offset; PKZIP: local file header offset
        std::uint64_t compressed_size = 0;    // RPKG: == data_size; PKZIP: compressed payload size
        std::uint64_t data_size = 0;          // Uncompressed size
        std::uint64_t attrib = 0;
        std::uint64_t time = 0;
        std::uint32_t crc32 = 0;
        std::uint16_t compression_method = 0; // 0 = STORE / raw RPKG, 8 = DEFLATE
        std::string name;                     // Original filename spelling (UTF-8)
        std::string rel_orig;                 // Original relative path with '/' separator (UTF-8)
        std::string rel_lower;                // Lowercase relative path with '/' separator (UTF-8)
        bool is_dir = false;
        bool in_archive = true;               // false for merged physical/ROM entries in directory listings
        bool uid_cached = false;              // true when ZIP CD extra field 0x5953 ('SY') recorded CheckedUid status
        bool has_valid_uid = false;           // valid Symbian CheckedUid triple when uid_cached == true
        std::array<std::uint32_t, 3> cached_uids{};
        bool sid_cached = false;              // true when ZIP CD extra field 0x5953 ('SY') recorded E32Image SID
        std::uint32_t cached_sid = 0;         // E32Image V-header secure_id (0 if not a V-format E32Image)
    };

    class rpkg_archive {
#if EKA2L1_PLATFORM(WIN32)
        FILE *file_ = nullptr;
        mutable std::mutex io_mutex_;
#else
        int fd_ = -1;
#endif
        rofs_archive_format format_ = rofs_archive_format::rpkg_v1;
        std::uint64_t file_size_ = 0;
        std::uint32_t machine_uid_ = 0;
        std::unordered_map<std::string, rpkg_entry_record> entries_;
        std::unordered_map<std::string, std::vector<rpkg_entry_record>> dirs_;
        std::vector<std::string> file_keys_;

        struct cache_item {
            std::string key;
            std::shared_ptr<const std::vector<std::uint8_t>> data;
        };

        mutable std::mutex cache_mutex_;
        mutable std::list<cache_item> cache_lru_;
        mutable std::unordered_map<std::string, std::list<cache_item>::iterator> cache_map_;
        mutable std::size_t cache_bytes_ = 0;

        mutable std::mutex access_trace_mutex_;
        mutable std::unordered_set<std::string> accessed_set_;
        mutable std::vector<std::string> accessed_order_;

        void record_entry_access(const std::string &rel_lower) const;

        static constexpr std::size_t kMaxCacheBytes = 8 * 1024 * 1024;
        static constexpr std::size_t kMaxCacheEntryBytes = 4 * 1024 * 1024;

        bool parse_rpkg();
        bool parse_pkzip();
        void register_entry(const std::string &rel_orig, bool is_dir_entry, const rpkg_entry_record &tmpl,
            std::unordered_map<std::string, std::unordered_map<std::string, std::size_t>> &dir_child_idx);

    public:
        rpkg_archive() = default;
        ~rpkg_archive();

        rpkg_archive(const rpkg_archive &) = delete;
        rpkg_archive &operator=(const rpkg_archive &) = delete;

        static std::shared_ptr<rpkg_archive> open(const host_path &archive_path);
        static bool is_pkzip_file(const host_path &archive_path);

        rofs_archive_format format() const {
            return format_;
        }

        std::uint32_t machine_uid() const {
            return machine_uid_;
        }

        std::uint64_t archive_size() const {
            return file_size_;
        }

        const std::vector<std::string> &file_keys() const {
            return file_keys_;
        }

        const rpkg_entry_record *find_entry(const std::string &rel_lower) const;
        const rpkg_entry_record *find_file(const std::string &rel_lower) const;
        const std::vector<rpkg_entry_record> *list_dir(const std::string &dir_lower) const;

        std::size_t read_at(std::uint64_t offset, void *buf, std::size_t len) const;
        bool resolve_payload_offset(const rpkg_entry_record &rec, std::uint64_t &payload_offset_out) const;
        std::shared_ptr<const std::vector<std::uint8_t>> read_decompressed_entry(const rpkg_entry_record &rec) const;
        bool read_entry_prefix(const rpkg_entry_record &rec, void *dst, std::size_t len) const;
        bool extract_to_file(const rpkg_entry_record &rec, const host_path &dest) const;
        std::vector<std::string> accessed_entries() const;
    };
}
