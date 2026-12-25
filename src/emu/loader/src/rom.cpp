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

#include <common/path_types.h>
#include <common/algorithm.h>
#include <common/buffer.h>
#include <common/bytepair.h>
#include <common/cvt.h>
#include <common/fileutils.h>
#include <common/log.h>
#include <common/path.h>
#include <common/platform.h>
#include <common/virtualmem.h>

#include <loader/rom.h>

#include <zlib.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>

#if !EKA2L1_PLATFORM(WIN32)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace eka2l1::loader {
    enum class file_attrib {
        dir = 0x0010
    };

    loader::rom_dir *rom::burn_tree_find_dir(const guest_path &vir_path) {
        if (root.root_dirs.empty()) {
            return nullptr;
        }

        auto ite = path_iterator_16(vir_path.utf16());
        loader::rom_dir *last_dir_found = &(root.root_dirs[0].dir);

        // Skip through the drive
        ite++;

        std::vector<guest_path> components;

        for (; ite; ite++) {
            components.emplace_back(*ite);
        }

        if (components.size() == 0) {
            return nullptr;
        }

        for (std::size_t i = 0; i < components.size(); i++) {
            loader::rom_dir temp;
            temp.name = components[i].utf16();

            auto res1 = std::lower_bound(last_dir_found->subdirs.begin(), last_dir_found->subdirs.end(), temp,
                [](const loader::rom_dir &lhs, const loader::rom_dir &rhs) { return guest_path(lhs.name) < guest_path(rhs.name); });

            if (res1 != last_dir_found->subdirs.end() && (guest_path(res1->name) == guest_path(temp.name))) {
                last_dir_found = &(last_dir_found->subdirs[std::distance(last_dir_found->subdirs.begin(), res1)]);
            } else {
                return nullptr;
            }
        }

        return last_dir_found;
    }

    std::optional<loader::rom_entry> rom::burn_tree_find_entry(const guest_path &vir_path) {
        loader::rom_dir *last_dir_found = burn_tree_find_dir(eka2l1::file_directory(vir_path, true));

        if (!last_dir_found) {
            return std::nullopt;
        }

        loader::rom_entry temp_entry;
        temp_entry.name = vir_path.filename().utf16();

        auto res2 = std::lower_bound(last_dir_found->entries.begin(), last_dir_found->entries.end(), temp_entry,
            [](const loader::rom_entry &lhs, const loader::rom_entry &rhs) { return guest_path(lhs.name) < guest_path(rhs.name); });

        if (res2 != last_dir_found->entries.end() && !res2->dir && (guest_path(temp_entry.name) == guest_path(res2->name))) {
            return *res2;
        }

        return std::nullopt;
    }

    uint32_t rom_to_offset(address romstart, address off) {
        return off - romstart;
    }

    static rom_header read_rom_header(common::ro_stream *stream) {
        rom_header header;

        [[maybe_unused]] std::size_t readed_size = 0;

        readed_size += stream->read(header.jump, sizeof(header.jump));
        readed_size += stream->read(&header.restart_vector, 4);
        readed_size += stream->read(&header.eka2_diff0, sizeof(header.eka2_diff0));
        readed_size += stream->read(&header.rom_base, 4);
        readed_size += stream->read(&header.rom_size, 4);
        readed_size += stream->read(&header.rom_root_dir_list, 4);
        readed_size += stream->read(&header.kern_data_address, 4);
        readed_size += stream->read(&header.kern_limit, 4);
        readed_size += stream->read(&header.primary_file, 4);
        readed_size += stream->read(&header.secondary_file, 4);
        readed_size += stream->read(&header.checksum, 4);

        // From this section, all read are weird
        // TODO: Check the spec again
        readed_size += stream->read(&header.eka2_diff1, sizeof(header.eka2_diff1));

        readed_size += stream->read(&header.rom_section_header, 4);
        readed_size += stream->read(&header.total_sv_data_size, 4);
        readed_size += stream->read(&header.variant_file, 4);
        readed_size += stream->read(&header.extension_file, 4);
        readed_size += stream->read(&header.reloc_info, 4);

        readed_size += stream->read(&header.old_trace_mask, 4);
        readed_size += stream->read(&header.user_data_addr, 4);
        readed_size += stream->read(&header.total_user_data_size, 4);

        readed_size += stream->read(&header.debug_port, 4);

        if (header.rom_base != EKA1_ROM_BASE) {
            readed_size += stream->read(&header.major, 1);
            readed_size += stream->read(&header.minor, 1);
            readed_size += stream->read(&header.build, 2);
        }

        readed_size += stream->read(&header.compress_type, 4);
        readed_size += stream->read(&header.compress_size, 4);
        readed_size += stream->read(&header.uncompress_size, 4);

        if (header.rom_base != EKA1_ROM_BASE) {
            readed_size += stream->read(&header.disabled_caps, sizeof(header.disabled_caps));
            readed_size += stream->read(&header.trace_mask, sizeof(header.trace_mask));
            readed_size += stream->read(&header.initial_btrace_filter, sizeof(header.initial_btrace_filter));

            readed_size += stream->read(&header.initial_btrace_buf, 4);
            readed_size += stream->read(&header.initial_btrace_mode, 4);

            readed_size += stream->read(&header.pageable_rom_start, 4);
            readed_size += stream->read(&header.pageable_rom_size, 4);

            readed_size += stream->read(&header.rom_page_idx, 4);
            readed_size += stream->read(&header.compressed_unpaged_start, 4);

            readed_size += stream->read(&header.unpaged_compressed_size, 4);
            readed_size += stream->read(&header.hcr_file_addr, 4);
            readed_size += stream->read(header.spare, 4 * 36);
        } else {
            header.rom_page_idx = 0;
            header.pageable_rom_size = 0;
            header.pageable_rom_start = 0;
        }

        // TODO: Gonna do something with readed size
        // I suppose i can void all these stream->read, but I don't like to do so

        return header;
    }

    static rom_dir read_rom_dir(rom &romf, common::ro_stream *stream);

    static rom_entry read_rom_entry(rom &romf, rom_dir *mother, common::ro_stream *stream) {
        rom_entry entry;

        std::size_t readed_size = 0;

        readed_size += stream->read(&entry.size, 4);
        readed_size += stream->read(&entry.address_lin, 4);
        readed_size += stream->read(&entry.attrib, 1);
        readed_size += stream->read(&entry.name_len, 1);

        if (readed_size != 10) {
            LOG_ERROR(LOADER, "Can't read entry header!");
            return entry;
        }

        readed_size = 0;

        entry.name.resize(entry.name_len);

        if (stream->read(entry.name.data(), 2 * entry.name_len) != (2 * entry.name_len)) {
            LOG_ERROR(LOADER, "Can't read entry name!");
        }

        if (entry.attrib & static_cast<int>(file_attrib::dir)) {
            const auto crr_pos = stream->tell();
            stream->seek(rom_to_offset(romf.header.rom_base, entry.address_lin), common::seek_where::beg);

            entry.dir = std::make_optional<rom_dir>(read_rom_dir(romf, stream));
            entry.dir->name = entry.name;
            mother->subdirs.push_back(entry.dir.value());

            stream->seek(crr_pos, common::seek_where::beg);
        }

        return entry;
    }

    static rom_dir read_rom_dir(rom &romf, common::ro_stream *stream) {
        rom_dir dir;

        const auto old_off = stream->tell();

        if (stream->read(&dir.size, 4) != 4) {
            LOG_ERROR(LOADER, "Can't read directory size!");
            return dir;
        }

        while (stream->tell() - old_off < dir.size) {
            dir.entries.push_back(read_rom_entry(romf, &dir, stream));

            if (stream->tell() % 4 != 0) {
                stream->seek(2, common::seek_where::cur);
            }
        }

        // Sort this for lower_bound binary search
        std::sort(dir.entries.begin(), dir.entries.end(), [](const rom_entry &lhs, const rom_entry &rhs) {
            return guest_path(lhs.name) < guest_path(rhs.name);
        });

        // Sort this for lower_bound binary search
        std::sort(dir.subdirs.begin(), dir.subdirs.end(), [](const rom_dir &lhs, const rom_dir &rhs) {
            return guest_path(lhs.name) < guest_path(rhs.name);
        });

        return dir;
    }

    static root_dir read_root_dir(rom &romf, common::ro_stream *stream) {
        root_dir rdir;

        if (stream->read(&rdir.hardware_variant, 4) != 4) {
            LOG_ERROR(LOADER, "Can't read hardware variant of root directory!");
            return rdir;
        }

        if (stream->read(&rdir.addr_lin, 4) != 4) {
            LOG_ERROR(LOADER, "Can't read linear address of root directory!");
            return rdir;
        }

        stream->seek(rom_to_offset(romf.header.rom_base, rdir.addr_lin), common::seek_where::beg);
        rdir.dir = read_rom_dir(romf, stream);

        return rdir;
    }

    static root_dir_list read_root_dir_list(rom &romf, common::ro_stream *stream) {
        root_dir_list list;

        if (stream->read(&list.num_root_dirs, 4) != 4) {
            LOG_ERROR(LOADER, "Can't read number of directories in root directory!");
            return list;
        }

        for (int i = 0; i < list.num_root_dirs; i++) {
            const auto last_pos = stream->tell();
            list.root_dirs.push_back(read_root_dir(romf, stream));
            stream->seek(last_pos, common::seek_where::beg);
        }

        // Sort this for lower_bound binary search
        std::sort(list.root_dirs.begin(), list.root_dirs.end(), [](const root_dir &lhs, const root_dir &rhs) {
            return (guest_path(lhs.dir.name) < guest_path(rhs.dir.name));
        });

        return list;
    }

    std::optional<rom> load_rom(common::ro_stream *stream) {
        rom romf;
        romf.header = read_rom_header(stream);

        // Seek to the first entry
        stream->seek(rom_to_offset(romf.header.rom_base, romf.header.rom_root_dir_list),
            common::seek_where::beg);

        romf.root = read_root_dir_list(romf, stream);

        // Nothing in the header identifies a ROM image, so a file that is not one at all still parses -
        // it just ends up with no root directory, because the offsets read out of it point nowhere. Say
        // so here instead of handing back a rom whose burn tree every caller then has to guard against.
        if (romf.root.root_dirs.empty()) {
            LOG_ERROR(LOADER, "ROM image has no root directory, it is likely not a ROM at all");
            return std::nullopt;
        }

        return romf;
    }

    host_path resolve_rom_source_path(const host_path &path) {
        const host_path pointer_path(path.utf8() + ".path");
        if (!common::exists(pointer_path)) {
            return path;
        }
        common::ro_std_file_stream stream(pointer_path, true);
        if (!stream.valid()) {
            return path;
        }
        const std::uint64_t sz = stream.size();
        if (sz == 0 || sz > 4096) {
            return path;
        }
        std::string target(static_cast<std::size_t>(sz), '\0');
        if (stream.read(target.data(), target.size()) != target.size()) {
            return path;
        }
        while (!target.empty()
            && (target.back() == '\n' || target.back() == '\r' || target.back() == ' ' || target.back() == '\t')) {
            target.pop_back();
        }
        return target.empty() ? path : host_path(target);
    }

    namespace {
        std::uint32_t read_u32_le(const std::uint8_t *p) {
            return static_cast<std::uint32_t>(p[0])
                | (static_cast<std::uint32_t>(p[1]) << 8)
                | (static_cast<std::uint32_t>(p[2]) << 16)
                | (static_cast<std::uint32_t>(p[3]) << 24);
        }

        std::uint64_t read_u64_le(const std::uint8_t *p) {
            return static_cast<std::uint64_t>(read_u32_le(p))
                | (static_cast<std::uint64_t>(read_u32_le(p + 4)) << 32);
        }
    }

    paged_rom::~paged_rom() {
        if (zstream_) {
            auto *zs = static_cast<z_stream *>(zstream_);
            inflateEnd(zs);
            delete zs;
            zstream_ = nullptr;
        }
#if EKA2L1_PLATFORM(WIN32)
        if (win_file_) {
            fclose(static_cast<FILE *>(win_file_));
            win_file_ = nullptr;
        }
#else
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
#endif
    }

    std::size_t paged_rom::read_file_at(const std::uint64_t offset, void *dst, const std::size_t len) {
        if (len == 0 || offset > file_size_ || len > file_size_ - offset) {
            return 0;
        }
#if EKA2L1_PLATFORM(WIN32)
        FILE *f = static_cast<FILE *>(win_file_);
        if (!f || _fseeki64(f, static_cast<__int64>(offset), SEEK_SET) != 0) {
            return 0;
        }
        return fread(dst, 1, len, f);
#else
        if (fd_ < 0) {
            return 0;
        }
        std::size_t done = 0;
        auto *p = static_cast<std::uint8_t *>(dst);
        while (done < len) {
            const ssize_t n = ::pread(fd_, p + done, len - done, static_cast<off_t>(offset + done));
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                break;
            }
            if (n == 0) {
                break;
            }
            done += static_cast<std::size_t>(n);
        }
        return done;
#endif
    }

    std::shared_ptr<paged_rom> paged_rom::open(const host_path &path) {
        constexpr std::size_t kHeaderBytes = 64;
        constexpr std::size_t kMinChunkBytes = 4096;
        constexpr std::size_t kMaxChunkBytes = 256 * 1024;
        constexpr std::uint64_t kMinRomBytes = 512;
        constexpr std::uint64_t kMaxRomBytes = 512ULL * 1024ULL * 1024ULL;
        constexpr std::size_t kMaxMetaRawBytes = 4 * 1024 * 1024;
        constexpr std::size_t kInitialBlockBytes = 256 * 1024;

        const host_path resolved = resolve_rom_source_path(path);
        auto inst = std::make_shared<paged_rom>();

#if EKA2L1_PLATFORM(WIN32)
        FILE *f = common::open_c_file(resolved, "rb");
        if (!f) {
            LOG_ERROR(LOADER, "Unable to open seekable ROM {}", resolved);
            return nullptr;
        }
        if (_fseeki64(f, 0, SEEK_END) != 0) {
            fclose(f);
            return nullptr;
        }
        const __int64 fsz = _ftelli64(f);
        if (fsz < static_cast<__int64>(kHeaderBytes)) {
            fclose(f);
            return nullptr;
        }
        inst->win_file_ = f;
        inst->file_size_ = static_cast<std::uint64_t>(fsz);
#else
        const int fd = ::open(resolved.utf8().c_str(), O_RDONLY);
        if (fd < 0) {
            LOG_ERROR(LOADER, "Unable to open seekable ROM {}", resolved);
            return nullptr;
        }
        struct stat st{};
        if (::fstat(fd, &st) != 0 || st.st_size < static_cast<off_t>(kHeaderBytes)) {
            ::close(fd);
            return nullptr;
        }
        inst->fd_ = fd;
        inst->file_size_ = static_cast<std::uint64_t>(st.st_size);
#endif

        const std::size_t init_take = static_cast<std::size_t>(
            std::min<std::uint64_t>(kInitialBlockBytes, inst->file_size_));
        std::vector<std::uint8_t> init_buf(init_take);
        if (inst->read_file_at(0, init_buf.data(), init_take) != init_take) {
            LOG_ERROR(LOADER, "Failed reading seekable ROM header from {}", resolved);
            return nullptr;
        }

        if (std::memcmp(init_buf.data(), SEEKABLE_ROM_MAGIC, 8) != 0) {
            return nullptr;
        }

        const std::uint32_t version = read_u32_le(init_buf.data() + 8);
        const std::uint32_t flags = read_u32_le(init_buf.data() + 12);
        const std::uint32_t chunk_size = read_u32_le(init_buf.data() + 16);
        const std::uint32_t chunk_count = read_u32_le(init_buf.data() + 20);
        const std::uint64_t raw_size = read_u64_le(init_buf.data() + 24);
        const std::uint32_t rom_base = read_u32_le(init_buf.data() + 32);
        const std::uint32_t rom_size = read_u32_le(init_buf.data() + 36);
        const std::uint32_t index_offset = read_u32_le(init_buf.data() + 40);
        const std::uint32_t meta_offset = read_u32_le(init_buf.data() + 44);
        const std::uint32_t meta_comp_size = read_u32_le(init_buf.data() + 48);
        const std::uint32_t meta_raw_size = read_u32_le(init_buf.data() + 52);

        if (version != SEEKABLE_ROM_VERSION || flags != 0) {
            LOG_ERROR(LOADER, "Unsupported seekable ROM version={} flags={} in {}", version, flags, resolved);
            return nullptr;
        }
        if (chunk_size < kMinChunkBytes || chunk_size > kMaxChunkBytes || (chunk_size & (chunk_size - 1)) != 0) {
            LOG_ERROR(LOADER, "Invalid seekable ROM chunk size {} in {}", chunk_size, resolved);
            return nullptr;
        }
        if (raw_size < kMinRomBytes || raw_size > kMaxRomBytes) {
            LOG_ERROR(LOADER, "Invalid seekable ROM raw size {} in {}", raw_size, resolved);
            return nullptr;
        }
        const std::uint64_t expected_chunks = (raw_size + chunk_size - 1) / chunk_size;
        if (chunk_count == 0 || static_cast<std::uint64_t>(chunk_count) != expected_chunks) {
            LOG_ERROR(LOADER, "Mismatched seekable ROM chunk count {} vs {} in {}", chunk_count, expected_chunks, resolved);
            return nullptr;
        }

        const std::uint64_t index_bytes = static_cast<std::uint64_t>(chunk_count) * 16ULL;
        if (index_offset < kHeaderBytes || static_cast<std::uint64_t>(index_offset) > inst->file_size_
            || index_bytes > inst->file_size_ - index_offset) {
            LOG_ERROR(LOADER, "Seekable ROM index table out of bounds in {}", resolved);
            return nullptr;
        }

        auto read_span = [&](const std::uint64_t off, const std::size_t len, std::vector<std::uint8_t> &out) -> bool {
            out.resize(len);
            if (len == 0) {
                return true;
            }
            if (off <= init_buf.size() && len <= init_buf.size() - off) {
                std::memcpy(out.data(), init_buf.data() + off, len);
                return true;
            }
            return inst->read_file_at(off, out.data(), len) == len;
        };

        std::vector<std::uint8_t> idx_buf;
        if (!read_span(index_offset, static_cast<std::size_t>(index_bytes), idx_buf)) {
            LOG_ERROR(LOADER, "Failed reading seekable ROM index table from {}", resolved);
            return nullptr;
        }

        std::uint32_t shift = 0;
        while ((1u << shift) < chunk_size) {
            ++shift;
        }

        inst->raw_size_ = raw_size;
        inst->chunk_size_ = chunk_size;
        inst->chunk_shift_ = shift;
        inst->chunk_count_ = chunk_count;
        inst->rom_base_ = rom_base;
        inst->rom_size_ = rom_size;
        inst->chunks_.resize(chunk_count);

        for (std::uint32_t i = 0; i < chunk_count; ++i) {
            const std::uint8_t *e = idx_buf.data() + static_cast<std::size_t>(i) * 16;
            seekable_chunk_desc desc;
            desc.data_offset = read_u64_le(e);
            desc.comp_size = read_u32_le(e + 8);
            desc.flags = read_u32_le(e + 12);

            if ((desc.flags & ~3u) != 0) {
                LOG_ERROR(LOADER, "Seekable ROM chunk {} has invalid flags 0x{:X}", i, desc.flags);
                return nullptr;
            }
            const auto method = static_cast<seekable_chunk_method>(desc.flags & 3u);
            const std::uint64_t chunk_off = static_cast<std::uint64_t>(i) << shift;
            const std::size_t raw_len = static_cast<std::size_t>(std::min<std::uint64_t>(chunk_size, raw_size - chunk_off));

            if (method == seekable_chunk_method::zero || method == seekable_chunk_method::fill_ff) {
                if (desc.comp_size != 0) {
                    LOG_ERROR(LOADER, "Seekable ROM fill chunk {} has non-zero size {}", i, desc.comp_size);
                    return nullptr;
                }
            } else if (method == seekable_chunk_method::store) {
                if (desc.comp_size != raw_len || desc.data_offset > inst->file_size_
                    || desc.comp_size > inst->file_size_ - desc.data_offset) {
                    LOG_ERROR(LOADER, "Seekable ROM store chunk {} out of bounds", i);
                    return nullptr;
                }
            } else {
                if (desc.comp_size == 0 || desc.comp_size > chunk_size + 1024
                    || desc.data_offset > inst->file_size_
                    || desc.comp_size > inst->file_size_ - desc.data_offset) {
                    LOG_ERROR(LOADER, "Seekable ROM deflate chunk {} out of bounds", i);
                    return nullptr;
                }
            }
            inst->chunks_[i] = desc;
        }

        if (meta_offset != 0) {
            if (meta_comp_size == 0 || meta_raw_size < 4 || meta_raw_size > kMaxMetaRawBytes
                || static_cast<std::uint64_t>(meta_offset) > inst->file_size_
                || meta_comp_size > inst->file_size_ - meta_offset) {
                LOG_ERROR(LOADER, "Seekable ROM metadata table bounds invalid in {}", resolved);
                return nullptr;
            }
            std::vector<std::uint8_t> meta_comp;
            if (!read_span(meta_offset, meta_comp_size, meta_comp)) {
                LOG_ERROR(LOADER, "Failed reading seekable ROM metadata table from {}", resolved);
                return nullptr;
            }
            std::vector<std::uint8_t> meta_raw(meta_raw_size);
            z_stream mzs{};
            if (inflateInit2(&mzs, -MAX_WBITS) != Z_OK) {
                return nullptr;
            }
            mzs.next_in = meta_comp.data();
            mzs.avail_in = static_cast<uInt>(meta_comp.size());
            mzs.next_out = meta_raw.data();
            mzs.avail_out = static_cast<uInt>(meta_raw.size());
            const int zret = inflate(&mzs, Z_FINISH);
            const std::size_t produced = static_cast<std::size_t>(mzs.total_out);
            inflateEnd(&mzs);
            if (zret != Z_STREAM_END || produced != meta_raw_size) {
                LOG_ERROR(LOADER, "Failed inflating seekable ROM metadata table in {} (zret={})", resolved, zret);
                return nullptr;
            }
            const std::uint32_t entry_count = read_u32_le(meta_raw.data());
            if (4ULL + static_cast<std::uint64_t>(entry_count) * 24ULL != meta_raw_size) {
                LOG_ERROR(LOADER, "Seekable ROM metadata entry count mismatch in {}", resolved);
                return nullptr;
            }
            inst->entry_meta_.reserve(entry_count);
            for (std::uint32_t i = 0; i < entry_count; ++i) {
                const std::uint8_t *rec = meta_raw.data() + 4 + static_cast<std::size_t>(i) * 24;
                const address addr_lin = read_u32_le(rec);
                rom_entry_cached_meta meta;
                meta.uids[0] = read_u32_le(rec + 4);
                meta.uids[1] = read_u32_le(rec + 8);
                meta.uids[2] = read_u32_le(rec + 12);
                meta.secure_id = read_u32_le(rec + 16);
                const std::uint32_t mflags = read_u32_le(rec + 20);
                meta.has_valid_checked_uid = (mflags & 1u) != 0;
                meta.has_e32_sid = (mflags & 2u) != 0;
                meta.has_raw_uids = (mflags & 4u) != 0;
                inst->entry_meta_[addr_lin] = meta;
            }
        }

        auto *zs = new z_stream{};
        if (inflateInit2(zs, -MAX_WBITS) != Z_OK) {
            delete zs;
            return nullptr;
        }
        inst->zstream_ = zs;

        inst->loaded_words_ = (chunk_count + 63) / 64;
        inst->loaded_bits_ = std::make_unique<std::atomic<std::uint64_t>[]>(inst->loaded_words_);
        for (std::size_t i = 0; i < inst->loaded_words_; ++i) {
            inst->loaded_bits_[i].store(0, std::memory_order_relaxed);
        }

        return inst;
    }

    bool paged_rom::materialize_chunk_locked(const std::uint32_t chunk_idx, std::uint8_t *dst) {
        const seekable_chunk_desc &desc = chunks_[chunk_idx];
        const std::uint64_t chunk_off = static_cast<std::uint64_t>(chunk_idx) << chunk_shift_;
        const std::size_t raw_len = static_cast<std::size_t>(
            std::min<std::uint64_t>(chunk_size_, raw_size_ - chunk_off));
        const auto method = static_cast<seekable_chunk_method>(desc.flags & 3u);

        if (method == seekable_chunk_method::zero) {
            std::memset(dst, 0, raw_len);
            return true;
        }
        if (method == seekable_chunk_method::fill_ff) {
            std::memset(dst, 0xFF, raw_len);
            return true;
        }
        if (method == seekable_chunk_method::store) {
            if (read_file_at(desc.data_offset, dst, raw_len) != raw_len) {
                LOG_ERROR(LOADER, "Failed reading stored ROM chunk {}", chunk_idx);
                return false;
            }
            compressed_bytes_read_.fetch_add(raw_len, std::memory_order_relaxed);
            return true;
        }

        if (comp_scratch_.size() < desc.comp_size) {
            comp_scratch_.resize(desc.comp_size);
        }
        if (read_file_at(desc.data_offset, comp_scratch_.data(), desc.comp_size) != desc.comp_size) {
            LOG_ERROR(LOADER, "Failed reading compressed ROM chunk {}", chunk_idx);
            return false;
        }
        compressed_bytes_read_.fetch_add(desc.comp_size, std::memory_order_relaxed);

        auto *zs = static_cast<z_stream *>(zstream_);
        if (!zs || inflateReset(zs) != Z_OK) {
            LOG_ERROR(LOADER, "Failed resetting inflate stream for ROM chunk {}", chunk_idx);
            return false;
        }
        zs->next_in = comp_scratch_.data();
        zs->avail_in = static_cast<uInt>(desc.comp_size);
        zs->next_out = dst;
        zs->avail_out = static_cast<uInt>(raw_len);
        const int zret = inflate(zs, Z_FINISH);
        if (zret != Z_STREAM_END || static_cast<std::size_t>(zs->total_out) != raw_len) {
            LOG_ERROR(LOADER, "Failed inflating ROM chunk {} (zret={}, out={}/{})",
                chunk_idx, zret, static_cast<std::size_t>(zs->total_out), raw_len);
            return false;
        }
        return true;
    }

    void paged_rom::bind_target(std::uint8_t *target_buf, const std::size_t target_size) {
        std::lock_guard<std::mutex> lock(load_mutex_);
        target_buf_ = target_buf;
        target_size_ = target_size;
        scratch_chunk_idx_ = 0xFFFFFFFFu;
        scratch_chunk_buf_.clear();
        for (std::size_t i = 0; i < loaded_words_; ++i) {
            loaded_bits_[i].store(0, std::memory_order_relaxed);
        }
        chunks_loaded_.store(0, std::memory_order_relaxed);
        compressed_bytes_read_.store(0, std::memory_order_relaxed);
    }

    void paged_rom::unbind_target() {
        std::lock_guard<std::mutex> lock(load_mutex_);
        target_buf_ = nullptr;
        target_size_ = 0;
    }

    bool paged_rom::ensure_chunks(const std::uint32_t first_chunk, const std::uint32_t last_chunk) {
        if (first_chunk > last_chunk || last_chunk >= chunk_count_) {
            return false;
        }
        std::lock_guard<std::mutex> lock(load_mutex_);
        if (!target_buf_ || target_size_ < raw_size_) {
            return false;
        }
        for (std::uint32_t ci = first_chunk; ci <= last_chunk; ++ci) {
            const std::uint64_t mask = 1ULL << (ci & 63);
            if ((loaded_bits_[ci >> 6].load(std::memory_order_relaxed) & mask) != 0) {
                continue;
            }
            std::uint8_t *dst = target_buf_ + (static_cast<std::size_t>(ci) << chunk_shift_);
            if (!materialize_chunk_locked(ci, dst)) {
                return false;
            }
            loaded_bits_[ci >> 6].fetch_or(mask, std::memory_order_release);
            chunks_loaded_.fetch_add(1, std::memory_order_relaxed);
        }
        return true;
    }

    bool paged_rom::read_at(const std::uint64_t offset, void *dst, const std::size_t len) {
        if (len == 0) {
            return true;
        }
        if (offset > raw_size_ || len > raw_size_ - offset) {
            return false;
        }
        const std::uint32_t first_chunk = static_cast<std::uint32_t>(offset >> chunk_shift_);
        const std::uint32_t last_chunk = static_cast<std::uint32_t>((offset + len - 1) >> chunk_shift_);

        std::lock_guard<std::mutex> lock(load_mutex_);
        if (target_buf_ && target_size_ >= raw_size_) {
            for (std::uint32_t ci = first_chunk; ci <= last_chunk; ++ci) {
                const std::uint64_t mask = 1ULL << (ci & 63);
                if ((loaded_bits_[ci >> 6].load(std::memory_order_relaxed) & mask) != 0) {
                    continue;
                }
                std::uint8_t *cdst = target_buf_ + (static_cast<std::size_t>(ci) << chunk_shift_);
                if (!materialize_chunk_locked(ci, cdst)) {
                    return false;
                }
                loaded_bits_[ci >> 6].fetch_or(mask, std::memory_order_release);
                chunks_loaded_.fetch_add(1, std::memory_order_relaxed);
            }
            std::memcpy(dst, target_buf_ + offset, len);
            return true;
        }

        if (scratch_chunk_buf_.size() < chunk_size_) {
            scratch_chunk_buf_.resize(chunk_size_);
        }
        auto *out = static_cast<std::uint8_t *>(dst);
        std::size_t copied = 0;
        for (std::uint32_t ci = first_chunk; ci <= last_chunk; ++ci) {
            if (scratch_chunk_idx_ != ci) {
                if (!materialize_chunk_locked(ci, scratch_chunk_buf_.data())) {
                    scratch_chunk_idx_ = 0xFFFFFFFFu;
                    return false;
                }
                scratch_chunk_idx_ = ci;
            }
            const std::uint64_t chunk_start = static_cast<std::uint64_t>(ci) << chunk_shift_;
            const std::size_t in_chunk_off = (ci == first_chunk) ? static_cast<std::size_t>(offset - chunk_start) : 0;
            const std::size_t chunk_raw_len = static_cast<std::size_t>(
                std::min<std::uint64_t>(chunk_size_, raw_size_ - chunk_start));
            const std::size_t take = std::min<std::size_t>(len - copied, chunk_raw_len - in_chunk_off);
            std::memcpy(out + copied, scratch_chunk_buf_.data() + in_chunk_off, take);
            copied += take;
        }
        return true;
    }

    std::vector<std::uint32_t> paged_rom::loaded_chunk_indices() const {
        std::vector<std::uint32_t> out;
        out.reserve(chunks_loaded_.load(std::memory_order_relaxed));
        for (std::uint32_t ci = 0; ci < chunk_count_; ++ci) {
            if ((loaded_bits_[ci >> 6].load(std::memory_order_acquire) & (1ULL << (ci & 63))) != 0) {
                out.push_back(ci);
            }
        }
        return out;
    }

    std::optional<rom> load_rom_from_pager(paged_rom *pager) {
        if (!pager) {
            return std::nullopt;
        }
        paged_rom_stream stream(pager);
        auto res = load_rom(reinterpret_cast<common::ro_stream *>(&stream));
        if (res.has_value()) {
            res->entry_meta = pager->entry_meta();
        }
        return res;
    }

    bool is_seekable_rom_file(const host_path &path) {
        const host_path resolved = resolve_rom_source_path(path);
        std::uint8_t magic[8]{};
#if EKA2L1_PLATFORM(WIN32)
        FILE *f = common::open_c_file(resolved, "rb");
        if (!f) {
            return false;
        }
        const bool ok = fread(magic, 1, 8, f) == 8;
        fclose(f);
        return ok && std::memcmp(magic, SEEKABLE_ROM_MAGIC, 8) == 0;
#else
        const int fd = ::open(resolved.utf8().c_str(), O_RDONLY);
        if (fd < 0) {
            return false;
        }
        const ssize_t n = ::pread(fd, magic, 8, 0);
        ::close(fd);
        return n == 8 && std::memcmp(magic, SEEKABLE_ROM_MAGIC, 8) == 0;
#endif
    }

    bool is_gzip_file(const host_path &path) {
        const host_path resolved = resolve_rom_source_path(path);
        std::uint8_t magic[2]{};
#if EKA2L1_PLATFORM(WIN32)
        FILE *f = common::open_c_file(resolved, "rb");
        if (!f) {
            return false;
        }
        const bool ok = fread(magic, 1, 2, f) == 2;
        fclose(f);
        return ok && magic[0] == 0x1F && magic[1] == 0x8B;
#else
        const int fd = ::open(resolved.utf8().c_str(), O_RDONLY);
        if (fd < 0) {
            return false;
        }
        const ssize_t n = ::pread(fd, magic, 2, 0);
        ::close(fd);
        return n == 2 && magic[0] == 0x1F && magic[1] == 0x8B;
#endif
    }

    bool load_rom_file_to_memory(const host_path &path, void *&out_buf, std::size_t &out_size, std::size_t &out_cap) {
        out_buf = nullptr;
        out_size = 0;
        out_cap = 0;

        constexpr std::size_t kChunkBytes = 256 * 1024;
        constexpr std::size_t kMinRomBytes = 512;
        constexpr std::size_t kMaxRomBytes = 512ULL * 1024ULL * 1024ULL;

        const host_path resolved = resolve_rom_source_path(path);

#if EKA2L1_PLATFORM(WIN32)
        FILE *file = common::open_c_file(resolved, "rb");
        if (!file) {
            LOG_ERROR(LOADER, "Unable to open ROM file {}", resolved);
            return false;
        }
        if (_fseeki64(file, 0, SEEK_END) != 0) {
            fclose(file);
            return false;
        }
        const __int64 file_len_signed = _ftelli64(file);
        if (file_len_signed <= 0) {
            fclose(file);
            return false;
        }
        const std::uint64_t file_size = static_cast<std::uint64_t>(file_len_signed);
        auto read_chunk_at = [file](const std::uint64_t off, void *dst, const std::size_t len) -> std::size_t {
            if (_fseeki64(file, static_cast<__int64>(off), SEEK_SET) != 0) {
                return 0;
            }
            return fread(dst, 1, len, file);
        };
        auto close_handle = [file]() { fclose(file); };
#else
        const int fd = ::open(resolved.utf8().c_str(), O_RDONLY);
        if (fd < 0) {
            LOG_ERROR(LOADER, "Unable to open ROM file {}", resolved);
            return false;
        }
        struct stat st{};
        if (::fstat(fd, &st) != 0 || st.st_size <= 0) {
            ::close(fd);
            return false;
        }
        const std::uint64_t file_size = static_cast<std::uint64_t>(st.st_size);
        auto read_chunk_at = [fd](const std::uint64_t off, void *dst, const std::size_t len) -> std::size_t {
            std::size_t done = 0;
            auto *p = static_cast<std::uint8_t *>(dst);
            while (done < len) {
                const ssize_t n = ::pread(fd, p + done, len - done, static_cast<off_t>(off + done));
                if (n < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    break;
                }
                if (n == 0) {
                    break;
                }
                done += static_cast<std::size_t>(n);
            }
            return done;
        };
        auto close_handle = [fd]() { ::close(fd); };
#endif

        std::vector<std::uint8_t> in_buf(std::min<std::size_t>(kChunkBytes, static_cast<std::size_t>(file_size)));
        const std::size_t first_got = read_chunk_at(0, in_buf.data(), in_buf.size());
        if (first_got < 2) {
            close_handle();
            return false;
        }

        const bool is_seekable = (first_got >= 8 && std::memcmp(in_buf.data(), SEEKABLE_ROM_MAGIC, 8) == 0);
        if (is_seekable) {
            close_handle();
            auto pager = paged_rom::open(resolved);
            if (!pager) {
                return false;
            }
            const std::size_t total = static_cast<std::size_t>(pager->raw_size());
            void *buf = common::map_memory(total);
            if (!buf || !common::commit(buf, total, prot_read_write)) {
                if (buf) {
                    common::unmap_memory(buf, total);
                }
                return false;
            }
            pager->bind_target(static_cast<std::uint8_t *>(buf), total);
            const bool ok = pager->ensure_chunks(0, pager->chunk_count() - 1);
            pager->unbind_target();
            if (!ok) {
                common::unmap_memory(buf, total);
                return false;
            }
            out_buf = buf;
            out_size = total;
            out_cap = total;
            return true;
        }

        const bool is_gzip = (in_buf[0] == 0x1F && in_buf[1] == 0x8B);
        if (!is_gzip) {
            if (file_size < kMinRomBytes || file_size > kMaxRomBytes) {
                close_handle();
                LOG_ERROR(LOADER, "Raw ROM size {} out of bounds", file_size);
                return false;
            }
            const std::size_t total = static_cast<std::size_t>(file_size);
            void *buf = common::map_memory(total);
            if (!buf || !common::commit(buf, total, prot_read_write)) {
                if (buf) {
                    common::unmap_memory(buf, total);
                }
                close_handle();
                return false;
            }
            std::memcpy(buf, in_buf.data(), first_got);
            std::size_t done = first_got;
            while (done < total) {
                const std::size_t take = std::min<std::size_t>(kChunkBytes, total - done);
                const std::size_t got = read_chunk_at(done, static_cast<std::uint8_t *>(buf) + done, take);
                if (got != take) {
                    common::unmap_memory(buf, total);
                    close_handle();
                    return false;
                }
                done += got;
            }
            close_handle();
            out_buf = buf;
            out_size = total;
            out_cap = total;
            return true;
        }

        if (file_size < 18) {
            close_handle();
            return false;
        }

        std::uint8_t trailer[4]{};
        std::uint32_t isize_hint = 0;
        if (read_chunk_at(file_size - 4, trailer, 4) == 4) {
            isize_hint = static_cast<std::uint32_t>(trailer[0])
                | (static_cast<std::uint32_t>(trailer[1]) << 8)
                | (static_cast<std::uint32_t>(trailer[2]) << 16)
                | (static_cast<std::uint32_t>(trailer[3]) << 24);
        }

        std::size_t cap = (isize_hint >= kMinRomBytes && isize_hint <= kMaxRomBytes)
            ? static_cast<std::size_t>(isize_hint)
            : std::clamp<std::size_t>(static_cast<std::size_t>(std::min<std::uint64_t>(file_size * 2ULL, kMaxRomBytes)),
                1024 * 1024, kMaxRomBytes);

        void *buf = common::map_memory(cap);
        if (!buf || !common::commit(buf, cap, prot_read_write)) {
            if (buf) {
                common::unmap_memory(buf, cap);
            }
            close_handle();
            return false;
        }

        z_stream zs{};
        if (inflateInit2(&zs, 16 + MAX_WBITS) != Z_OK) {
            common::unmap_memory(buf, cap);
            close_handle();
            return false;
        }

        std::uint64_t file_pos = first_got;
        zs.next_in = in_buf.data();
        zs.avail_in = static_cast<uInt>(first_got);
        std::size_t total_out = 0;

        auto fail_gzip = [&]() {
            inflateEnd(&zs);
            common::unmap_memory(buf, cap);
            close_handle();
            return false;
        };

        auto refill_input = [&]() -> bool {
            if (zs.avail_in > 0) {
                return true;
            }
            if (file_pos >= file_size) {
                return false;
            }
            const std::size_t take = static_cast<std::size_t>(
                std::min<std::uint64_t>(kChunkBytes, file_size - file_pos));
            if (in_buf.size() < take) {
                in_buf.resize(take);
            }
            const std::size_t got = read_chunk_at(file_pos, in_buf.data(), take);
            if (got != take) {
                return false;
            }
            file_pos += got;
            zs.next_in = in_buf.data();
            zs.avail_in = static_cast<uInt>(got);
            return true;
        };

        while (true) {
            if (zs.avail_in == 0 && !refill_input()) {
                LOG_ERROR(LOADER, "Truncated gzip ROM stream in {}", resolved);
                return fail_gzip();
            }

            // When output fills cap (common when cap == gzip ISIZE hint and the 8-byte trailer
            // arrives in the next chunk), probe 1 byte first so consuming the gzip trailer never
            // triggers a spurious 2x buffer doubling or false overflow at kMaxRomBytes.
            std::uint8_t overflow_probe = 0;
            const bool at_cap = (total_out == cap);
            uInt avail_out = 1;
            if (at_cap) {
                zs.next_out = &overflow_probe;
            } else {
                const std::size_t space = cap - total_out;
                avail_out = static_cast<uInt>(std::min<std::size_t>(space, static_cast<std::size_t>(0x7FFFFFFFU)));
                zs.next_out = static_cast<std::uint8_t *>(buf) + total_out;
            }
            zs.avail_out = avail_out;

            const int zret = inflate(&zs, Z_NO_FLUSH);
            const std::size_t produced = avail_out - zs.avail_out;

            if (at_cap) {
                if (produced > 0) {
                    if (cap >= kMaxRomBytes) {
                        LOG_ERROR(LOADER, "Gzip ROM exceeds {} byte maximum in {}", kMaxRomBytes, resolved);
                        return fail_gzip();
                    }
                    const std::size_t new_cap = std::min<std::size_t>(
                        kMaxRomBytes, std::max<std::size_t>(cap * 2, cap + 4 * 1024 * 1024));
                    void *new_buf = common::map_memory(new_cap);
                    if (!new_buf || !common::commit(new_buf, new_cap, prot_read_write)) {
                        if (new_buf) {
                            common::unmap_memory(new_buf, new_cap);
                        }
                        return fail_gzip();
                    }
                    std::memcpy(new_buf, buf, total_out);
                    common::unmap_memory(buf, cap);
                    buf = new_buf;
                    cap = new_cap;
                    static_cast<std::uint8_t *>(buf)[total_out++] = overflow_probe;
                }
            } else {
                total_out += produced;
            }

            if (zret == Z_STREAM_END) {
                if (zs.avail_in == 0 && file_pos >= file_size) {
                    break;
                }
                // Support concatenated multi-member gzip streams; reject non-gzip trailing garbage.
                if (zs.avail_in == 0 && !refill_input()) {
                    break;
                }
                if (zs.avail_in >= 2 && zs.next_in[0] == 0x1F && zs.next_in[1] == 0x8B) {
                    if (inflateReset(&zs) != Z_OK) {
                        return fail_gzip();
                    }
                    continue;
                }
                if (zs.avail_in == 1 && file_pos < file_size) {
                    const std::uint8_t b0 = zs.next_in[0];
                    std::uint8_t b1 = 0;
                    if (b0 == 0x1F && read_chunk_at(file_pos, &b1, 1) == 1 && b1 == 0x8B) {
                        in_buf[0] = b0;
                        in_buf[1] = b1;
                        file_pos += 1;
                        const std::size_t more = static_cast<std::size_t>(
                            std::min<std::uint64_t>(kChunkBytes - 2, file_size - file_pos));
                        if (more > 0) {
                            if (read_chunk_at(file_pos, in_buf.data() + 2, more) != more) {
                                return fail_gzip();
                            }
                            file_pos += more;
                        }
                        zs.next_in = in_buf.data();
                        zs.avail_in = static_cast<uInt>(2 + more);
                        if (inflateReset(&zs) != Z_OK) {
                            return fail_gzip();
                        }
                        continue;
                    }
                }
                LOG_ERROR(LOADER, "Trailing non-gzip data after ROM stream in {}", resolved);
                return fail_gzip();
            }

            if (zret != Z_OK) {
                LOG_ERROR(LOADER, "Gzip ROM inflate failed (code {}) in {}", zret, resolved);
                return fail_gzip();
            }
        }

        inflateEnd(&zs);
        close_handle();

        if (total_out < kMinRomBytes) {
            common::unmap_memory(buf, cap);
            LOG_ERROR(LOADER, "Inflated gzip ROM too small ({} bytes)", total_out);
            return false;
        }

        out_buf = buf;
        out_size = total_out;
        out_cap = cap;
        return true;
    }

    int defrag_rom(common::ro_stream *stream, common::wo_stream *dest_stream) {
        std::optional<rom> rom_parse = load_rom(stream);
        if (!rom_parse.has_value()) {
            return ROM_DEFRAG_ERROR_INVALID_ROM;
        }

        static constexpr std::uint32_t EKA1_ROM_BASE = 0x50000000;
        if (rom_parse->header.rom_base == EKA1_ROM_BASE) {
            return 0;
        }

        if (rom_parse->header.compress_type != 0) {
            LOG_ERROR(LOADER, "ROM is wholely compressed with type 0x{:X}, currently unsupported", rom_parse->header.compress_type);
            return ROM_DEFRAG_ERROR_UNSUPPORTED;
        }

        if (!rom_parse->header.rom_page_idx) {
            return 0;
        }

        stream->seek(0, common::seek_where::beg);

        // The unpaged part of the ROM should be copied identically
        static constexpr std::int64_t CHUNK_SIZE = 0x10000;
        std::vector<std::uint8_t> buffer;
        std::int64_t left = rom_parse->header.pageable_rom_start;

        while (left > 0) {
            const std::int64_t take = common::min(left, CHUNK_SIZE);
            buffer.resize(take);

            if (stream->read(buffer.data(), take) != take) {
                return ROM_DEFRAG_ERROR_READ_WRITE_FAIL;
            }

            if (dest_stream->write(buffer.data(), take) != take) {
                return ROM_DEFRAG_ERROR_READ_WRITE_FAIL;
            }

            left -= take;
        }

        static constexpr std::uint32_t EKA_ROM_PAGE_SIZE = 0x1000;

        const std::uint32_t total_page_to_seek = (rom_parse->header.uncompress_size - rom_parse->header.pageable_rom_start
                                                     + EKA_ROM_PAGE_SIZE - 1)
            / EKA_ROM_PAGE_SIZE;
        const std::uint32_t page_start = rom_parse->header.pageable_rom_start / EKA_ROM_PAGE_SIZE;

        buffer.resize(EKA_ROM_PAGE_SIZE);
        std::vector<std::uint8_t> source_buffer;

        for (std::size_t i = 0; i < total_page_to_seek; i++) {
            stream->seek(rom_parse->header.rom_page_idx + (page_start + i) * sizeof(rom_page_info),
                common::seek_where::beg);

            rom_page_info info;
            if (stream->read(&info, sizeof(info)) != sizeof(info)) {
                return 0;
            }

            if (!(info.paging_attrib & rom_page_info::attrib::pageable)) {
                LOG_ERROR(LOADER, "Page {} is not pageable!", page_start + i);
                return ROM_DEFRAG_ERROR_UNSUPPORTED;
            }

            if (info.data_size == 0) {
                std::fill(buffer.begin(), buffer.end(), 0xFF);
            } else {
                stream->seek(info.data_start, common::seek_where::beg);
                source_buffer.resize(info.data_size);

                if (stream->read(source_buffer.data(), info.data_size) != info.data_size) {
                    return ROM_DEFRAG_ERROR_READ_WRITE_FAIL;
                }

                if (info.compression_type == rom_page_info::compression::none) {
                    std::copy(source_buffer.begin(), source_buffer.end(), buffer.begin());
                } else {
                    const int result = common::bytepair_decompress(buffer.data(), static_cast<std::uint32_t>(buffer.size()),
                        source_buffer.data(), static_cast<std::uint32_t>(source_buffer.size()));

                    if (result < 0) {
                        LOG_ERROR(LOADER, "Decompression failed for page {}!", page_start + i);
                        return ROM_DEFRAG_ERROR_READ_WRITE_FAIL;
                    }
                }
            }

            if (dest_stream->write(buffer.data(), buffer.size()) != buffer.size()) {
                return ROM_DEFRAG_ERROR_READ_WRITE_FAIL;
            }
        }

        return 1;
    }

    static bool dump_rom_file(common::ro_stream *stream, rom_entry &entry, const host_path &path_base, const std::uint32_t rom_base,
        std::size_t &passed_size, progress_changed_callback progress_cb, cancel_requested_callback cancel_cb) {
        const host_path fname = path_base.resolve_guest(guest_path(entry.name));

        common::wo_std_file_stream file_out_stream(eka2l1::host_path{common::ucs2_to_utf8(fname)}, true);
        stream->seek(entry.address_lin - rom_base, common::seek_where::beg);

        static constexpr std::int64_t MAX_CHUNK_SIZE = 0x10000;
        std::int64_t size_left = static_cast<std::int64_t>(entry.size);

        std::vector<char> buf;

        while (size_left > 0) {
            if (cancel_cb && cancel_cb()) {
                return false;
            }

            const std::int64_t size_take = common::min(MAX_CHUNK_SIZE, size_left);
            buf.resize(size_take);

            stream->read(buf.data(), buf.size());
            file_out_stream.write(buf.data(), buf.size());

            passed_size += size_take;
            if (progress_cb) {
                progress_cb(passed_size, stream->size());
            }

            size_left -= size_take;
        }

        return true;
    }

    static bool dump_rom_directory(common::ro_stream *stream, rom_dir &dir, host_path base, std::uint32_t rom_base,
        std::size_t &passed_size, progress_changed_callback progress_cb, cancel_requested_callback cancel_cb) {
        common::create_directories(base);

        for (auto &entry : dir.entries) {
            if (!(entry.attrib & 0x10) && (entry.size != 0)) {
                if (!dump_rom_file(stream, entry, base, rom_base, passed_size, progress_cb, cancel_cb)) {
                    return false;
                }
            }
        }

        for (auto &subdir : dir.subdirs) {
            const host_path new_base = base.resolve_guest(guest_path(subdir.name));

            if (!dump_rom_directory(stream, subdir, new_base, rom_base, passed_size, progress_cb, cancel_cb)) {
                return false;
            }
        }

        return true;
    }

    bool dump_rom_files(common::ro_stream *stream, const host_path &dest_base, progress_changed_callback progress_cb, cancel_requested_callback cancel_cb) {
        std::optional<rom> rom_parse_result = load_rom(stream);
        if (!rom_parse_result.has_value()) {
            return false;
        }

        std::size_t passed_size = 0;

        for (root_dir &rdir : rom_parse_result->root.root_dirs) {
            if (!dump_rom_directory(stream, rdir.dir, dest_base, rom_parse_result->header.rom_base, passed_size, progress_cb, cancel_cb)) {
                return false;
            }
        }

        if (progress_cb)
            progress_cb(1, 1);

        return true;
    }
}
