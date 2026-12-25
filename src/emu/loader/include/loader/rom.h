/*
 * Copyright (c) 2018 EKA2L1 Team.
 * 
 * This file is part of EKA2L1 project 
 * (see bentokun.github.com/EKA2L1).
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

#include <common/buffer.h>
#include <common/types.h>
#include <mem/control.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace eka2l1 {
    namespace common {
        class ro_stream;
        class wo_stream;
    }

    namespace loader {
        static constexpr std::uint32_t EKA1_ROM_BASE = 0x50000000;

        struct demand_paging_config {
            uint16_t min_pages;
            uint16_t max_pages;
            uint16_t young_old_ratio;
            uint16_t spare[3];
        };

        struct security_info {
            uint32_t secure_id;
            uint32_t vendor_id;
            uint32_t caps[2];
        };

#pragma pack(push, 1)
        struct rom_page_info {
            enum attrib : uint8_t {
                pageable = 1 << 0
            };

            enum compression : uint8_t {
                none,
                bytepair
            };

            uint32_t data_start;
            uint16_t data_size;
            compression compression_type;
            attrib paging_attrib;
        };

        struct rom_header {
            uint8_t jump[124];
            address restart_vector;

            union {
                struct {
                    std::int64_t time;
                    std::uint32_t time_high;
                } eka2_diff0;

                struct {
                    std::uint8_t major;
                    std::uint8_t minor;
                    std::uint16_t build;
                    std::int64_t time;
                } eka1_diff0;
            };

            // 8c = 16 * 8 + 12 = 128 + 12 = 140
            address rom_base;
            uint32_t rom_size;
            address rom_root_dir_list;
            address kern_data_address;
            address kern_limit;
            // Offset to the first file
            address primary_file;
            address secondary_file;
            uint32_t checksum;

            union {
                struct {
                    std::uint32_t hardware;
                    std::int64_t lang;
                    std::uint32_t kern_config_flags;
                    address rom_exception_search_tab;
                    std::uint32_t rom_header_size;
                } eka2_diff1;

                struct {
                    std::int64_t lang;
                    std::uint32_t hardware;
                    std::int32_t size_x;
                    std::int32_t size_y;
                    std::uint32_t bits_per_pixel;
                } eka1_diff1;
            };

            static_assert(sizeof(eka2_diff1) == 24);
            static_assert(sizeof(eka1_diff1) == 24);

            address rom_section_header;
            int32_t total_sv_data_size;

            address variant_file; // Offset to file describes variant
            address extension_file;
            address reloc_info;
            uint32_t old_trace_mask;
            address user_data_addr;
            int32_t total_user_data_size;

            uint32_t debug_port;

            uint8_t major;
            uint8_t minor;
            uint16_t build;

            uint32_t compress_type;
            uint32_t compress_size;

            uint32_t uncompress_size;

            uint32_t disabled_caps[2];
            uint32_t trace_mask[8];
            uint32_t initial_btrace_filter[8];

            int initial_btrace_buf;
            int initial_btrace_mode;

            int pageable_rom_start;
            int pageable_rom_size;

            int rom_page_idx;

            demand_paging_config demand_page_config;

            std::uint32_t compressed_unpaged_start;
            std::uint32_t unpaged_compressed_size;
            std::uint32_t unpaged_uncompressed_size;

            uint32_t hcr_file_addr;
            uint32_t spare[36];
        };

        static_assert(sizeof(rom_header) == 512);
#pragma pack(pop)

        struct rom_section_header {
            uint8_t major;
            uint8_t minor;
            uint16_t build;

            uint32_t checksum;
            uint64_t lang;
        };

        struct rom_entry;

        struct rom_dir {
            int size;
            utf16_str name;

            std::vector<rom_entry> entries;

            // Subdirs filtering
            std::vector<rom_dir> subdirs;
        };

        struct rom_entry {
            uint32_t size;
            uint32_t address_lin;
            uint8_t attrib;
            uint8_t name_len;
            utf16_str name;

            // If the entry is really pointed to a directory entry
            // this will provide it
            std::optional<rom_dir> dir;
        };

        struct rom_dir_sort_info {
            uint16_t subdir_count;
            uint16_t file_count;

            uint16_t *entry_offset;
        };

        struct root_dir {
            uint32_t hardware_variant;
            address addr_lin;

            rom_dir dir;
        };

        struct root_dir_list {
            int num_root_dirs;
            std::vector<root_dir> root_dirs;

            root_dir &operator[](uint32_t idx) {
                return root_dirs[idx];
            }
        };

        struct rom_entry_cached_meta {
            std::uint32_t uids[3]{ 0xDEADBEEF, 0xDEADBEEF, 0xDEADBEEF };
            std::uint32_t secure_id{ 0 };
            bool has_valid_checked_uid{ false };
            bool has_raw_uids{ false };
            bool has_e32_sid{ false };
        };

        struct rom {
            rom_header header;
            rom_section_header section_header;

            root_dir_list root;
            std::unordered_map<address, rom_entry_cached_meta> entry_meta;

            loader::rom_dir *burn_tree_find_dir(const guest_path &vir_path);
            std::optional<loader::rom_entry> burn_tree_find_entry(const guest_path &vir_path);
        };

        static constexpr char SEEKABLE_ROM_MAGIC[8] = { 'E', 'K', 'A', '2', 'R', 'O', 'M', '1' };
        static constexpr std::uint32_t SEEKABLE_ROM_VERSION = 1;

        enum class seekable_chunk_method : std::uint8_t {
            store = 0,
            deflate = 1,
            zero = 2,
            fill_ff = 3
        };

        struct seekable_chunk_desc {
            std::uint64_t data_offset{ 0 };
            std::uint32_t comp_size{ 0 };
            std::uint32_t flags{ 0 };
        };

        class paged_rom : public mem::rom_pager {
            int fd_{ -1 };
            void *win_file_{ nullptr };
            std::uint64_t file_size_{ 0 };
            std::uint64_t raw_size_{ 0 };
            std::uint32_t chunk_size_{ 0 };
            std::uint32_t chunk_shift_{ 0 };
            std::uint32_t chunk_count_{ 0 };
            address rom_base_{ 0 };
            std::uint32_t rom_size_{ 0 };

            std::vector<seekable_chunk_desc> chunks_;
            std::unordered_map<address, rom_entry_cached_meta> entry_meta_;

            std::unique_ptr<std::atomic<std::uint64_t>[]> loaded_bits_;
            std::size_t loaded_words_{ 0 };

            mutable std::mutex load_mutex_;
            std::uint8_t *target_buf_{ nullptr };
            std::size_t target_size_{ 0 };
            std::vector<std::uint8_t> comp_scratch_;
            std::vector<std::uint8_t> scratch_chunk_buf_;
            std::uint32_t scratch_chunk_idx_{ 0xFFFFFFFFu };
            void *zstream_{ nullptr };

            std::atomic<std::uint32_t> chunks_loaded_{ 0 };
            std::atomic<std::uint64_t> compressed_bytes_read_{ 0 };

            std::size_t read_file_at(std::uint64_t offset, void *dst, std::size_t len);
            bool materialize_chunk_locked(std::uint32_t chunk_idx, std::uint8_t *dst);

        public:
            paged_rom() = default;
            ~paged_rom() override;

            paged_rom(const paged_rom &) = delete;
            paged_rom &operator=(const paged_rom &) = delete;

            static std::shared_ptr<paged_rom> open(const host_path &path);

            void bind_target(std::uint8_t *target_buf, std::size_t target_size);
            void unbind_target();

            bool ensure_chunks(std::uint32_t first_chunk, std::uint32_t last_chunk) override;
            bool read_at(std::uint64_t offset, void *dst, std::size_t len);

            std::uint64_t raw_size() const {
                return raw_size_;
            }

            std::uint32_t chunk_size() const {
                return chunk_size_;
            }

            std::uint32_t chunk_shift() const {
                return chunk_shift_;
            }

            std::uint32_t chunk_count() const {
                return chunk_count_;
            }

            address rom_base() const {
                return rom_base_;
            }

            std::uint32_t rom_size() const {
                return rom_size_;
            }

            const std::atomic<std::uint64_t> *loaded_bits() const {
                return loaded_bits_.get();
            }

            const std::unordered_map<address, rom_entry_cached_meta> &entry_meta() const {
                return entry_meta_;
            }

            std::uint32_t chunks_loaded_count() const {
                return chunks_loaded_.load(std::memory_order_relaxed);
            }

            std::uint64_t compressed_bytes_read() const {
                return compressed_bytes_read_.load(std::memory_order_relaxed);
            }

            std::vector<std::uint32_t> loaded_chunk_indices() const;
        };

        class paged_rom_stream : public common::ro_stream {
            paged_rom *pager_{ nullptr };
            std::uint64_t pos_{ 0 };

        public:
            explicit paged_rom_stream(paged_rom *pager)
                : pager_(pager)
                , pos_(0) {
            }

            bool valid() override {
                return pager_ != nullptr && pos_ < pager_->raw_size();
            }

            std::uint64_t read(void *buf, const std::uint64_t read_size) override {
                if (!pager_ || pos_ >= pager_->raw_size()) {
                    return 0;
                }
                const std::uint64_t avail = pager_->raw_size() - pos_;
                const std::size_t take = static_cast<std::size_t>(std::min<std::uint64_t>(read_size, avail));
                if (take == 0) {
                    return 0;
                }
                if (!pager_->read_at(pos_, buf, take)) {
                    return 0;
                }
                pos_ += take;
                return take;
            }

            void seek(const std::int64_t amount, common::seek_where wh) override {
                if (!pager_) {
                    return;
                }
                const std::int64_t sz = static_cast<std::int64_t>(pager_->raw_size());
                std::int64_t next = static_cast<std::int64_t>(pos_);
                switch (wh) {
                case common::seek_where::beg:
                    next = amount;
                    break;
                case common::seek_where::cur:
                    next += amount;
                    break;
                case common::seek_where::end:
                    next = sz + amount;
                    break;
                }
                if (next < 0) {
                    next = 0;
                } else if (next > sz) {
                    next = sz;
                }
                pos_ = static_cast<std::uint64_t>(next);
            }

            std::uint64_t tell() override {
                return pos_;
            }

            std::uint64_t left() override {
                return (pager_ && pos_ < pager_->raw_size()) ? (pager_->raw_size() - pos_) : 0;
            }

            std::uint64_t size() override {
                return pager_ ? pager_->raw_size() : 0;
            }
        };

        enum rom_defrag_error {
            ROM_DEFRAG_ERROR_INVALID_ROM = -1,
            ROM_DEFRAG_ERROR_UNSUPPORTED = -2,
            ROM_DEFRAG_ERROR_READ_WRITE_FAIL = -3
        };

        std::optional<rom> load_rom(common::ro_stream *stream);
        std::optional<rom> load_rom_from_pager(paged_rom *pager);

        /**
         * @brief Resolve a resident ROM path, following a sibling `<path>.path` pointer file if present.
         */
        host_path resolve_rom_source_path(const host_path &path);

        /**
         * @brief Check whether a file begins with gzip magic bytes (0x1F 0x8B).
         */
        bool is_gzip_file(const host_path &path);

        /**
         * @brief Check whether a file begins with seekable ROM container magic ("EKA2ROM1").
         */
        bool is_seekable_rom_file(const host_path &path);

        /**
         * @brief Load a raw or gzip-compressed ROM file into a single page-aligned memory buffer.
         *
         * Allocates via common::map_memory() and uses 256 KiB reads for fast WasmFS ContentFile
         * streaming. Caller owns out_buf and must release it with common::unmap_memory(out_buf, out_cap).
         */
        bool load_rom_file_to_memory(const host_path &path, void *&out_buf, std::size_t &out_size, std::size_t &out_cap);

        /**
         * @brief Defragment any pages of ROM that's compressed or just unzip the ROM overall
         * 
         * For EKA1 ROM, when detected, nothing will happen. That's the whole exception.
         * 
         * @param stream        The ROM binary stream.
         * @param dest_stream   Destination stream that will contains defrag'ed data.
         * 
         * @returns 0 on nothing happens, > 0 on success, < 0 on error.
         */
        int defrag_rom(common::ro_stream *stream, common::wo_stream *dest_stream);
        bool dump_rom_files(common::ro_stream *stream, const host_path &dest_base, progress_changed_callback progress_cb = nullptr,
            cancel_requested_callback cancel_cb = nullptr);
    }
}
