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

#include <vfs/rpkg_archive.h>

#include <common/buffer.h>
#include <common/cvt.h>
#include <common/fileutils.h>
#include <common/log.h>
#include <common/time.h>

#include <zlib.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>

#if !EKA2L1_PLATFORM(WIN32)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace eka2l1 {
    namespace {
        constexpr std::uint16_t kZipMethodStore = 0;
        constexpr std::uint16_t kZipMethodDeflate = 8;

        std::string ascii_lower(const std::string &in) {
            std::string out = in;
            for (char &c : out) {
                if (c >= 'A' && c <= 'Z') {
                    c = static_cast<char>(c - 'A' + 'a');
                }
            }
            return out;
        }

        std::uint16_t read_u16_le(const std::uint8_t *p) {
            return static_cast<std::uint16_t>(p[0])
                | (static_cast<std::uint16_t>(p[1]) << 8);
        }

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

        // Convert civil date (proleptic Gregorian) to days since 1970-01-01.
        std::int64_t days_from_civil(std::int64_t y, unsigned m, unsigned d) {
            y -= (m <= 2) ? 1 : 0;
            const std::int64_t era = (y >= 0 ? y : y - 399) / 400;
            const unsigned yoe = static_cast<unsigned>(y - era * 400);
            const unsigned doy = (153 * (m + (m > 2 ? static_cast<unsigned>(-3) : 9)) + 2) / 5 + d - 1;
            const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
            return era * 146097 + static_cast<std::int64_t>(doe) - 719468;
        }

        std::uint64_t dos_datetime_to_0ad(const std::uint16_t dos_date, const std::uint16_t dos_time) {
            const int year = static_cast<int>((dos_date >> 9) & 0x7F) + 1980;
            const unsigned month = static_cast<unsigned>((dos_date >> 5) & 0x0F);
            const unsigned day = static_cast<unsigned>(dos_date & 0x1F);
            if (month < 1 || month > 12 || day < 1 || day > 31) {
                return 0;
            }
            const unsigned hour = std::min<unsigned>(23, (dos_time >> 11) & 0x1F);
            const unsigned minute = std::min<unsigned>(59, (dos_time >> 5) & 0x3F);
            const unsigned second = std::min<unsigned>(59, (dos_time & 0x1F) * 2);
            const std::int64_t days = days_from_civil(year, month, day);
            if (days < 0) {
                return 0;
            }
            const std::uint64_t unix_secs = static_cast<std::uint64_t>(days) * 86400ULL
                + static_cast<std::uint64_t>(hour) * 3600ULL
                + static_cast<std::uint64_t>(minute) * 60ULL
                + static_cast<std::uint64_t>(second);
            return common::convert_microsecs_epoch_to_0ad(unix_secs);
        }

        bool normalize_zip_entry_path(const std::string &raw, std::string &rel_out, bool &is_dir_out) {
            std::string s = raw;
            for (char &c : s) {
                if (c == '\\') {
                    c = '/';
                }
            }
            // Strip optional leading drive prefix (e.g. "Z:/" or "z:/").
            if (s.size() >= 3 && std::isalpha(static_cast<unsigned char>(s[0])) && s[1] == ':' && s[2] == '/') {
                s.erase(0, 3);
            }
            while (!s.empty() && s.front() == '/') {
                s.erase(s.begin());
            }
            is_dir_out = !s.empty() && s.back() == '/';
            while (!s.empty() && s.back() == '/') {
                s.pop_back();
            }
            if (s.empty()) {
                return false;
            }
            // Reject path traversal components.
            std::size_t pos = 0;
            while (pos < s.size()) {
                const std::size_t slash = s.find('/', pos);
                const std::size_t len = (slash == std::string::npos) ? (s.size() - pos) : (slash - pos);
                if (len == 2 && s[pos] == '.' && s[pos + 1] == '.') {
                    return false;
                }
                if (slash == std::string::npos) {
                    break;
                }
                pos = slash + 1;
            }
            rel_out = std::move(s);
            return true;
        }
    }

    rpkg_archive::~rpkg_archive() {
#if EKA2L1_PLATFORM(WIN32)
        if (file_) {
            fclose(file_);
            file_ = nullptr;
        }
#else
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
#endif
    }

    bool rpkg_archive::is_pkzip_file(const host_path &archive_path) {
        std::uint8_t magic[4]{};
#if EKA2L1_PLATFORM(WIN32)
        FILE *f = common::open_c_file(archive_path, "rb");
        if (!f) {
            return false;
        }
        const bool ok = fread(magic, 1, 4, f) == 4;
        fclose(f);
        if (!ok) {
            return false;
        }
#else
        const int fd = ::open(archive_path.utf8().c_str(), O_RDONLY);
        if (fd < 0) {
            return false;
        }
        const ssize_t n = ::pread(fd, magic, 4, 0);
        ::close(fd);
        if (n != 4) {
            return false;
        }
#endif
        return magic[0] == 'P' && magic[1] == 'K'
            && ((magic[2] == 0x03 && magic[3] == 0x04) || (magic[2] == 0x05 && magic[3] == 0x06));
    }

    void rpkg_archive::register_entry(const std::string &rel_orig, const bool is_dir_entry,
        const rpkg_entry_record &tmpl,
        std::unordered_map<std::string, std::unordered_map<std::string, std::size_t>> &dir_child_idx) {
        std::string cur_orig;
        std::string cur_lower;
        std::size_t pos = 0;

        while (true) {
            const std::size_t slash = rel_orig.find('/', pos);
            const bool is_leaf = (slash == std::string::npos);
            const std::string comp = is_leaf
                ? rel_orig.substr(pos)
                : rel_orig.substr(pos, slash - pos);

            if (comp.empty() || comp == ".") {
                if (is_leaf) {
                    break;
                }
                pos = slash + 1;
                continue;
            }

            const std::string parent_lower = cur_lower;
            if (!cur_orig.empty()) {
                cur_orig.push_back('/');
                cur_lower.push_back('/');
            }
            cur_orig += comp;
            const std::string comp_lower = ascii_lower(comp);
            cur_lower += comp_lower;

            if (!is_leaf || is_dir_entry) {
                if (entries_.find(cur_lower) == entries_.end()) {
                    rpkg_entry_record drec;
                    drec.name = comp;
                    drec.rel_orig = cur_orig;
                    drec.rel_lower = cur_lower;
                    drec.time = tmpl.time;
                    drec.is_dir = true;
                    drec.in_archive = true;
                    entries_.emplace(cur_lower, drec);
                    dirs_.emplace(cur_lower, std::vector<rpkg_entry_record>{});

                    auto &idx_map = dir_child_idx[parent_lower];
                    if (idx_map.find(comp_lower) == idx_map.end()) {
                        auto &vec = dirs_[parent_lower];
                        idx_map.emplace(comp_lower, vec.size());
                        vec.push_back(std::move(drec));
                    }
                }
                if (is_leaf) {
                    break;
                }
                pos = slash + 1;
            } else {
                const auto existing_it = entries_.find(cur_lower);
                if (existing_it != entries_.end() && existing_it->second.is_dir) {
                    // Reject file colliding with an existing directory entry.
                    break;
                }
                rpkg_entry_record frec = tmpl;
                frec.name = comp;
                frec.rel_orig = cur_orig;
                frec.rel_lower = cur_lower;
                frec.is_dir = false;
                frec.in_archive = true;
                const bool inserted = (existing_it == entries_.end());
                entries_[cur_lower] = frec;
                if (inserted) {
                    file_keys_.push_back(cur_lower);
                }

                auto &idx_map = dir_child_idx[parent_lower];
                auto &vec = dirs_[parent_lower];
                auto it = idx_map.find(comp_lower);
                if (it == idx_map.end()) {
                    idx_map.emplace(comp_lower, vec.size());
                    vec.push_back(std::move(frec));
                } else {
                    vec[it->second] = std::move(frec);
                }
                break;
            }
        }
    }

    bool rpkg_archive::parse_rpkg() {
        std::uint8_t hdr[32]{};
        if (read_at(0, hdr, 16) != 16) {
            return false;
        }
        std::uint32_t magic[4]{};
        for (int i = 0; i < 4; ++i) {
            magic[i] = read_u32_le(hdr + i * 4);
        }
        if (magic[0] != 'R' || magic[1] != 'P' || magic[2] != 'K'
            || (magic[3] != 'G' && magic[3] != '2')) {
            return false;
        }

        const bool is_ver_one = (magic[3] == 'G');
        format_ = is_ver_one ? rofs_archive_format::rpkg_v1 : rofs_archive_format::rpkg_v2;
        const std::size_t tail_need = is_ver_one ? 8 : 16;
        if (read_at(16, hdr + 16, tail_need) != tail_need) {
            return false;
        }

        const std::uint32_t declared_count = read_u32_le(hdr + 20);
        if (!is_ver_one) {
            const std::uint32_t hdr_size = read_u32_le(hdr + 24);
            machine_uid_ = read_u32_le(hdr + 28);
            if (hdr_size != 32) {
                return false;
            }
        } else {
            machine_uid_ = 0;
        }

        rpkg_entry_record root_rec;
        root_rec.is_dir = true;
        entries_.emplace("", root_rec);
        dirs_.emplace("", std::vector<rpkg_entry_record>{});

        std::unordered_map<std::string, std::unordered_map<std::string, std::size_t>> dir_child_idx;
        std::vector<char16_t> path_buf;
        std::uint64_t pos = 16 + tail_need;
        std::uint32_t parsed_entries = 0;

        while (pos < file_size_) {
            std::uint8_t ehdr[24]{};
            const std::size_t got = read_at(pos, ehdr, 24);
            if (got == 0) {
                break;
            }
            if (got != 24) {
                return false;
            }
            pos += 24;

            const std::uint64_t attrib = read_u64_le(ehdr);
            const std::uint64_t mtime = read_u64_le(ehdr + 8);
            const std::uint64_t path_len = read_u64_le(ehdr + 16);
            if (path_len > 4096 || path_len * 2 + 8 > file_size_ - pos) {
                return false;
            }

            path_buf.resize(static_cast<std::size_t>(path_len));
            if (path_len > 0) {
                if (read_at(pos, path_buf.data(), static_cast<std::size_t>(path_len * 2)) != path_len * 2) {
                    return false;
                }
                pos += path_len * 2;
            }

            std::uint8_t sz_buf[8]{};
            if (read_at(pos, sz_buf, 8) != 8) {
                return false;
            }
            pos += 8;

            const std::uint64_t data_size = read_u64_le(sz_buf);
            if (data_size > file_size_ - pos) {
                return false;
            }
            const std::uint64_t data_offset = pos;
            pos += data_size;
            ++parsed_entries;

            if (path_len <= 3) {
                continue;
            }
            std::u16string rel_u16(path_buf.data() + 3, static_cast<std::size_t>(path_len - 3));
            std::string rel_orig = common::ucs2_to_utf8(rel_u16);
            for (char &c : rel_orig) {
                if (c == '\\') {
                    c = '/';
                }
            }
            while (!rel_orig.empty() && rel_orig.front() == '/') {
                rel_orig.erase(rel_orig.begin());
            }
            while (!rel_orig.empty() && rel_orig.back() == '/') {
                rel_orig.pop_back();
            }
            if (rel_orig.empty()) {
                continue;
            }

            rpkg_entry_record tmpl;
            tmpl.data_offset = data_offset;
            tmpl.compressed_size = data_size;
            tmpl.data_size = data_size;
            tmpl.attrib = attrib;
            tmpl.time = mtime;
            tmpl.compression_method = kZipMethodStore;
            register_entry(rel_orig, false, tmpl, dir_child_idx);
        }

        if (!is_ver_one && parsed_entries != declared_count) {
            return false;
        }
        return true;
    }

    bool rpkg_archive::parse_pkzip() {
        if (file_size_ < 22) {
            return false;
        }
        format_ = rofs_archive_format::pkzip;
        machine_uid_ = 0;

        // Read the last 4 KiB first so zero-comment ZIPs find EOCD in a single tail block.
        std::vector<std::uint8_t> tail;
        std::uint64_t tail_base = 0;
        std::size_t eocd_pos = std::string::npos;

        const std::array<std::uint64_t, 2> probe_sizes = { 4096ULL, 65557ULL };
        for (const std::uint64_t max_probe : probe_sizes) {
            const std::uint64_t probe_len = std::min<std::uint64_t>(file_size_, max_probe);
            tail_base = file_size_ - probe_len;
            tail.resize(static_cast<std::size_t>(probe_len));
            if (read_at(tail_base, tail.data(), tail.size()) != tail.size()) {
                return false;
            }
            if (tail.size() < 22) {
                return false;
            }
            for (std::size_t i = tail.size() - 22;; --i) {
                if (tail[i] == 0x50 && tail[i + 1] == 0x4B && tail[i + 2] == 0x05 && tail[i + 3] == 0x06) {
                    const std::uint16_t comment_len = read_u16_le(tail.data() + i + 20);
                    if (i + 22 + comment_len == tail.size()) {
                        eocd_pos = i;
                        break;
                    }
                }
                if (i == 0) {
                    break;
                }
            }
            if (eocd_pos != std::string::npos || probe_len == file_size_) {
                break;
            }
        }

        if (eocd_pos == std::string::npos) {
            LOG_ERROR(VFS, "PKZIP ROFS archive missing End of Central Directory record");
            return false;
        }

        const std::uint8_t *eocd = tail.data() + eocd_pos;
        const std::uint16_t disk_num = read_u16_le(eocd + 4);
        const std::uint16_t cd_disk = read_u16_le(eocd + 6);
        std::uint64_t total_entries = read_u16_le(eocd + 10);
        std::uint64_t cd_size = read_u32_le(eocd + 12);
        std::uint64_t cd_offset = read_u32_le(eocd + 16);

        if (disk_num != 0 || cd_disk != 0) {
            LOG_ERROR(VFS, "Multi-disk PKZIP ROFS archives are not supported");
            return false;
        }

        // Check for ZIP64 EOCD locator when 32-bit fields are saturated.
        if (total_entries == 0xFFFFULL || cd_size == 0xFFFFFFFFULL || cd_offset == 0xFFFFFFFFULL) {
            const std::uint64_t eocd_abs = tail_base + eocd_pos;
            if (eocd_abs < 20) {
                return false;
            }
            std::uint8_t loc[20]{};
            if (read_at(eocd_abs - 20, loc, 20) != 20 || read_u32_le(loc) != 0x07064B50U) {
                return false;
            }
            const std::uint64_t zip64_eocd_off = read_u64_le(loc + 8);
            if (zip64_eocd_off + 56 > file_size_) {
                return false;
            }
            std::uint8_t z64[56]{};
            if (read_at(zip64_eocd_off, z64, 56) != 56 || read_u32_le(z64) != 0x06064B50U) {
                return false;
            }
            total_entries = read_u64_le(z64 + 32);
            cd_size = read_u64_le(z64 + 40);
            cd_offset = read_u64_le(z64 + 48);
        }

        // Guard against corrupt or excessive central directory allocations.
        if (cd_size > 64ULL * 1024ULL * 1024ULL || cd_offset > file_size_ || cd_size > file_size_ - cd_offset) {
            LOG_ERROR(VFS, "PKZIP Central Directory bounds invalid (offset={}, size={}, file={})",
                cd_offset, cd_size, file_size_);
            return false;
        }

        std::vector<std::uint8_t> cd_buf(static_cast<std::size_t>(cd_size));
        if (cd_size > 0 && read_at(cd_offset, cd_buf.data(), cd_buf.size()) != cd_buf.size()) {
            LOG_ERROR(VFS, "Failed to read PKZIP Central Directory ({} bytes at {})", cd_size, cd_offset);
            return false;
        }

        rpkg_entry_record root_rec;
        root_rec.is_dir = true;
        entries_.emplace("", root_rec);
        dirs_.emplace("", std::vector<rpkg_entry_record>{});

        std::unordered_map<std::string, std::unordered_map<std::string, std::size_t>> dir_child_idx;
        std::size_t pos = 0;
        std::uint64_t parsed = 0;

        while (pos < cd_buf.size()) {
            if (cd_buf.size() - pos < 46) {
                return false;
            }
            const std::uint8_t *ch = cd_buf.data() + pos;
            if (read_u32_le(ch) != 0x02014B50U) {
                return false;
            }

            const std::uint16_t flags = read_u16_le(ch + 8);
            const std::uint16_t method = read_u16_le(ch + 10);
            const std::uint16_t dos_time = read_u16_le(ch + 12);
            const std::uint16_t dos_date = read_u16_le(ch + 14);
            const std::uint32_t entry_crc = read_u32_le(ch + 16);
            std::uint64_t comp_size = read_u32_le(ch + 20);
            std::uint64_t uncomp_size = read_u32_le(ch + 24);
            const std::uint16_t name_len = read_u16_le(ch + 28);
            const std::uint16_t extra_len = read_u16_le(ch + 30);
            const std::uint16_t comment_len = read_u16_le(ch + 32);
            const std::uint32_t ext_attr = read_u32_le(ch + 38);
            std::uint64_t local_hdr_off = read_u32_le(ch + 42);

            const std::size_t rec_len = 46U + name_len + extra_len + comment_len;
            if (rec_len > cd_buf.size() - pos) {
                return false;
            }

            // Parse ZIP64 (0x0001) and Symbian CheckedUid/SID cache (0x5953 'SY') extra fields.
            bool uid_cached = false;
            bool has_valid_uid = false;
            std::array<std::uint32_t, 3> cached_uids{};
            bool sid_cached = false;
            std::uint32_t cached_sid = 0;
            if (extra_len >= 4) {
                const std::uint8_t *ex = ch + 46 + name_len;
                std::size_t epos = 0;
                while (epos + 4 <= extra_len) {
                    const std::uint16_t tag = read_u16_le(ex + epos);
                    const std::uint16_t dsz = read_u16_le(ex + epos + 2);
                    epos += 4;
                    if (dsz > extra_len - epos) {
                        break;
                    }
                    if (tag == 0x0001) {
                        std::size_t off = 0;
                        if (uncomp_size == 0xFFFFFFFFULL && off + 8 <= dsz) {
                            uncomp_size = read_u64_le(ex + epos + off);
                            off += 8;
                        }
                        if (comp_size == 0xFFFFFFFFULL && off + 8 <= dsz) {
                            comp_size = read_u64_le(ex + epos + off);
                            off += 8;
                        }
                        if (local_hdr_off == 0xFFFFFFFFULL && off + 8 <= dsz) {
                            local_hdr_off = read_u64_le(ex + epos + off);
                            off += 8;
                        }
                    } else if (tag == 0x5953) {
                        if (dsz == 16) {
                            uid_cached = true;
                            has_valid_uid = true;
                            cached_uids[0] = read_u32_le(ex + epos);
                            cached_uids[1] = read_u32_le(ex + epos + 4);
                            cached_uids[2] = read_u32_le(ex + epos + 8);
                            sid_cached = true;
                            cached_sid = read_u32_le(ex + epos + 12);
                        } else if (dsz == 12) {
                            uid_cached = true;
                            has_valid_uid = true;
                            cached_uids[0] = read_u32_le(ex + epos);
                            cached_uids[1] = read_u32_le(ex + epos + 4);
                            cached_uids[2] = read_u32_le(ex + epos + 8);
                        } else if (dsz == 0) {
                            uid_cached = true;
                            has_valid_uid = false;
                            sid_cached = true;
                            cached_sid = 0;
                        }
                    }
                    epos += dsz;
                }
            }

            const std::string raw_name(reinterpret_cast<const char *>(ch + 46), name_len);
            pos += rec_len;
            ++parsed;

            if (flags & 0x0001U) {
                LOG_ERROR(VFS, "Encrypted PKZIP ROFS entry '{}' is not supported", raw_name);
                return false;
            }

            std::string rel_orig;
            bool is_dir_entry = false;
            if (!normalize_zip_entry_path(raw_name, rel_orig, is_dir_entry)) {
                continue;
            }
            if ((ext_attr & 0x10U) != 0 && uncomp_size == 0 && comp_size == 0) {
                is_dir_entry = true;
            }

            if (!is_dir_entry) {
                if (method != kZipMethodStore && method != kZipMethodDeflate) {
                    LOG_ERROR(VFS, "Unsupported PKZIP compression method {} for '{}'", method, rel_orig);
                    return false;
                }
                if (local_hdr_off + 30 > file_size_ || comp_size > file_size_ - (local_hdr_off + 30)) {
                    LOG_ERROR(VFS, "PKZIP entry '{}' local header bounds invalid", rel_orig);
                    return false;
                }
            }

            rpkg_entry_record tmpl;
            tmpl.data_offset = local_hdr_off;
            tmpl.compressed_size = comp_size;
            tmpl.data_size = uncomp_size;
            tmpl.attrib = 0;
            tmpl.time = dos_datetime_to_0ad(dos_date, dos_time);
            tmpl.crc32 = entry_crc;
            tmpl.compression_method = method;
            tmpl.uid_cached = uid_cached;
            tmpl.has_valid_uid = has_valid_uid;
            tmpl.cached_uids = cached_uids;
            tmpl.sid_cached = sid_cached;
            tmpl.cached_sid = cached_sid;
            register_entry(rel_orig, is_dir_entry, tmpl, dir_child_idx);
        }

        if (parsed != total_entries) {
            LOG_ERROR(VFS, "PKZIP Central Directory entry count mismatch (parsed={}, declared={})",
                parsed, total_entries);
            return false;
        }
        return true;
    }

    std::shared_ptr<rpkg_archive> rpkg_archive::open(const host_path &archive_path) {
        auto archive = std::make_shared<rpkg_archive>();

#if EKA2L1_PLATFORM(WIN32)
        archive->file_ = common::open_c_file(archive_path, "rb");
        if (!archive->file_) {
            return nullptr;
        }
        if (_fseeki64(archive->file_, 0, SEEK_END) != 0) {
            return nullptr;
        }
        const __int64 sz = _ftelli64(archive->file_);
        if (sz < 0) {
            return nullptr;
        }
        archive->file_size_ = static_cast<std::uint64_t>(sz);
#else
        archive->fd_ = ::open(archive_path.utf8().c_str(), O_RDONLY);
        if (archive->fd_ < 0) {
            return nullptr;
        }
        struct stat st{};
        if (::fstat(archive->fd_, &st) != 0 || st.st_size < 0) {
            return nullptr;
        }
        archive->file_size_ = static_cast<std::uint64_t>(st.st_size);
#endif

        if (archive->file_size_ < 4) {
            return nullptr;
        }

        std::uint8_t sniff[4]{};
        if (archive->read_at(0, sniff, 4) != 4) {
            return nullptr;
        }

        bool parsed = false;
        if (sniff[0] == 'P' && sniff[1] == 'K'
            && ((sniff[2] == 0x03 && sniff[3] == 0x04) || (sniff[2] == 0x05 && sniff[3] == 0x06))) {
            parsed = archive->parse_pkzip();
        } else if (sniff[0] == 'R' && sniff[1] == 0 && sniff[2] == 0 && sniff[3] == 0) {
            parsed = archive->parse_rpkg();
        }

        if (!parsed) {
            return nullptr;
        }
        return archive;
    }

    const rpkg_entry_record *rpkg_archive::find_entry(const std::string &rel_lower) const {
        const auto it = entries_.find(rel_lower);
        return (it != entries_.end()) ? &it->second : nullptr;
    }

    const rpkg_entry_record *rpkg_archive::find_file(const std::string &rel_lower) const {
        const auto *rec = find_entry(rel_lower);
        return (rec && !rec->is_dir) ? rec : nullptr;
    }

    const std::vector<rpkg_entry_record> *rpkg_archive::list_dir(const std::string &dir_lower) const {
        const auto it = dirs_.find(dir_lower);
        return (it != dirs_.end()) ? &it->second : nullptr;
    }

    std::size_t rpkg_archive::read_at(const std::uint64_t offset, void *buf, const std::size_t len) const {
        if (len == 0 || offset >= file_size_) {
            return 0;
        }
        const std::size_t clamped = static_cast<std::size_t>(std::min<std::uint64_t>(len, file_size_ - offset));
#if EKA2L1_PLATFORM(WIN32)
        std::lock_guard<std::mutex> lock(io_mutex_);
        if (!file_) {
            return 0;
        }
        if (_fseeki64(file_, static_cast<__int64>(offset), SEEK_SET) != 0) {
            return 0;
        }
        return fread(buf, 1, clamped, file_);
#else
        if (fd_ < 0) {
            return 0;
        }
        std::size_t done = 0;
        auto *dst = static_cast<std::uint8_t *>(buf);
        while (done < clamped) {
            const ssize_t n = ::pread(fd_, dst + done, clamped - done, static_cast<off_t>(offset + done));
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

    void rpkg_archive::record_entry_access(const std::string &rel_lower) const {
        if (rel_lower.empty()) {
            return;
        }
        std::lock_guard<std::mutex> lock(access_trace_mutex_);
        if (accessed_set_.insert(rel_lower).second) {
            accessed_order_.push_back(rel_lower);
        }
    }

    std::vector<std::string> rpkg_archive::accessed_entries() const {
        std::lock_guard<std::mutex> lock(access_trace_mutex_);
        return accessed_order_;
    }

    bool rpkg_archive::resolve_payload_offset(const rpkg_entry_record &rec, std::uint64_t &payload_offset_out) const {
        record_entry_access(rec.rel_lower);
        if (format_ != rofs_archive_format::pkzip) {
            if (rec.data_offset > file_size_ || rec.data_size > file_size_ - rec.data_offset) {
                return false;
            }
            payload_offset_out = rec.data_offset;
            return true;
        }
        std::uint8_t lfh[30]{};
        if (read_at(rec.data_offset, lfh, 30) != 30) {
            return false;
        }
        if (read_u32_le(lfh) != 0x04034B50U) {
            return false;
        }
        const std::uint16_t lfh_name_len = read_u16_le(lfh + 26);
        const std::uint16_t lfh_extra_len = read_u16_le(lfh + 28);
        const std::uint64_t payload_off = rec.data_offset + 30ULL + lfh_name_len + lfh_extra_len;
        if (payload_off > file_size_ || rec.compressed_size > file_size_ - payload_off) {
            return false;
        }
        payload_offset_out = payload_off;
        return true;
    }

    std::shared_ptr<const std::vector<std::uint8_t>> rpkg_archive::read_decompressed_entry(
        const rpkg_entry_record &rec) const {
        constexpr std::uint64_t kMaxEntryBytes = 256ULL * 1024ULL * 1024ULL;
        if (rec.is_dir || rec.data_size > kMaxEntryBytes) {
            return nullptr;
        }
        if (rec.data_size == 0) {
            if (format_ == rofs_archive_format::pkzip && rec.crc32 != 0) {
                LOG_ERROR(VFS, "PKZIP empty entry '{}' has non-zero CRC32", rec.rel_orig);
                return nullptr;
            }
            return std::make_shared<std::vector<std::uint8_t>>();
        }
        {
            std::lock_guard<std::mutex> lock(cache_mutex_);
            const auto it = cache_map_.find(rec.rel_lower);
            if (it != cache_map_.end()) {
                cache_lru_.splice(cache_lru_.begin(), cache_lru_, it->second);
                return it->second->data;
            }
        }

        std::uint64_t payload_off = 0;
        if (!resolve_payload_offset(rec, payload_off)) {
            return nullptr;
        }

        auto out = std::make_shared<std::vector<std::uint8_t>>(static_cast<std::size_t>(rec.data_size));

        if (rec.compression_method == kZipMethodStore) {
            if (read_at(payload_off, out->data(), out->size()) != out->size()) {
                return nullptr;
            }
            if (format_ == rofs_archive_format::pkzip) {
                const uLong actual_crc = ::crc32(0L, out->data(), static_cast<uInt>(out->size()));
                if (static_cast<std::uint32_t>(actual_crc) != rec.crc32) {
                    LOG_ERROR(VFS, "PKZIP STORE CRC32 mismatch for '{}'", rec.rel_orig);
                    return nullptr;
                }
            }
        } else if (rec.compression_method == kZipMethodDeflate) {
            z_stream zs{};
            if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) {
                return nullptr;
            }

            std::vector<std::uint8_t> in_buf(std::min<std::size_t>(
                65536, static_cast<std::size_t>(std::max<std::uint64_t>(1, rec.compressed_size))));
            std::uint64_t comp_left = rec.compressed_size;
            std::uint64_t comp_off = payload_off;
            std::size_t out_done = 0;
            int zret = Z_OK;

            while (zret != Z_STREAM_END) {
                if (zs.avail_in == 0) {
                    if (comp_left == 0) {
                        inflateEnd(&zs);
                        return nullptr;
                    }
                    const std::size_t take = static_cast<std::size_t>(
                        std::min<std::uint64_t>(comp_left, in_buf.size()));
                    if (read_at(comp_off, in_buf.data(), take) != take) {
                        inflateEnd(&zs);
                        return nullptr;
                    }
                    comp_off += take;
                    comp_left -= take;
                    zs.next_in = in_buf.data();
                    zs.avail_in = static_cast<uInt>(take);
                }

                const std::size_t out_space = out->size() - out_done;
                std::uint8_t overflow_probe = 0;
                uInt avail_out = 1;
                if (out_space > 0) {
                    avail_out = static_cast<uInt>(
                        std::min<std::size_t>(out_space, static_cast<std::size_t>(0x7FFFFFFFU)));
                    zs.next_out = out->data() + out_done;
                } else {
                    zs.next_out = &overflow_probe;
                }
                zs.avail_out = avail_out;

                zret = inflate(&zs, Z_NO_FLUSH);
                const std::size_t produced = avail_out - zs.avail_out;
                if (out_space == 0) {
                    if (produced > 0) {
                        LOG_ERROR(VFS, "PKZIP DEFLATE size overflow for '{}'", rec.rel_orig);
                        inflateEnd(&zs);
                        return nullptr;
                    }
                } else {
                    out_done += produced;
                }

                if (zret == Z_STREAM_END) {
                    break;
                }
                if (zret != Z_OK) {
                    LOG_ERROR(VFS, "PKZIP DEFLATE inflate error {} for '{}'", zret, rec.rel_orig);
                    inflateEnd(&zs);
                    return nullptr;
                }
            }

            inflateEnd(&zs);
            if (out_done != out->size()) {
                LOG_ERROR(VFS, "PKZIP DEFLATE size mismatch for '{}' (got={}, expected={})",
                    rec.rel_orig, out_done, out->size());
                return nullptr;
            }
            const uLong actual_crc = ::crc32(0L, out->data(), static_cast<uInt>(out->size()));
            if (static_cast<std::uint32_t>(actual_crc) != rec.crc32) {
                LOG_ERROR(VFS, "PKZIP DEFLATE CRC32 mismatch for '{}'", rec.rel_orig);
                return nullptr;
            }
        } else {
            return nullptr;
        }

        if (out->size() <= kMaxCacheEntryBytes) {
            std::lock_guard<std::mutex> lock(cache_mutex_);
            if (cache_map_.find(rec.rel_lower) == cache_map_.end()) {
                while (cache_bytes_ + out->size() > kMaxCacheBytes && !cache_lru_.empty()) {
                    const auto &victim = cache_lru_.back();
                    cache_bytes_ -= victim.data->size();
                    cache_map_.erase(victim.key);
                    cache_lru_.pop_back();
                }
                cache_lru_.push_front(cache_item{ rec.rel_lower, out });
                cache_map_.emplace(rec.rel_lower, cache_lru_.begin());
                cache_bytes_ += out->size();
            }
        }

        return out;
    }

    bool rpkg_archive::read_entry_prefix(const rpkg_entry_record &rec, void *dst, const std::size_t len) const {
        if (rec.is_dir || rec.data_size < len) {
            return false;
        }
        if (len == 0) {
            return true;
        }
        if (rec.compression_method == kZipMethodStore) {
            std::uint64_t payload_off = 0;
            if (!resolve_payload_offset(rec, payload_off)) {
                return false;
            }
            return read_at(payload_off, dst, len) == len;
        }
        if (rec.compression_method != kZipMethodDeflate) {
            return false;
        }

        // Fast path: check already-inflated LRU cache first.
        {
            std::lock_guard<std::mutex> lock(cache_mutex_);
            const auto it = cache_map_.find(rec.rel_lower);
            if (it != cache_map_.end() && it->second->data->size() >= len) {
                std::memcpy(dst, it->second->data->data(), len);
                return true;
            }
        }

        // Stream-inflate only the requested leading bytes without inflating the full payload.
        std::uint64_t payload_off = 0;
        if (!resolve_payload_offset(rec, payload_off)) {
            return false;
        }

        z_stream zs{};
        if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) {
            return false;
        }

        std::array<std::uint8_t, 4096> in_buf{};
        std::uint64_t comp_left = rec.compressed_size;
        std::uint64_t comp_off = payload_off;
        std::size_t out_done = 0;
        auto *out_bytes = static_cast<std::uint8_t *>(dst);
        std::size_t next_chunk = 512;

        while (out_done < len) {
            if (zs.avail_in == 0) {
                if (comp_left == 0) {
                    inflateEnd(&zs);
                    return false;
                }
                const std::size_t take = static_cast<std::size_t>(
                    std::min<std::uint64_t>(comp_left, std::min<std::size_t>(next_chunk, in_buf.size())));
                next_chunk = in_buf.size();
                if (read_at(comp_off, in_buf.data(), take) != take) {
                    inflateEnd(&zs);
                    return false;
                }
                comp_off += take;
                comp_left -= take;
                zs.next_in = in_buf.data();
                zs.avail_in = static_cast<uInt>(take);
            }

            zs.next_out = out_bytes + out_done;
            zs.avail_out = static_cast<uInt>(len - out_done);
            const int zret = inflate(&zs, Z_NO_FLUSH);
            out_done = len - zs.avail_out;
            if (zret == Z_STREAM_END) {
                break;
            }
            if (zret != Z_OK) {
                inflateEnd(&zs);
                return false;
            }
        }

        inflateEnd(&zs);
        return out_done == len;
    }

    bool rpkg_archive::extract_to_file(const rpkg_entry_record &rec, const host_path &dest) const {
        if (rec.is_dir) {
            common::create_directories(dest);
            return true;
        }
        if (rec.data_size == 0 && format_ == rofs_archive_format::pkzip && rec.crc32 != 0) {
            return false;
        }
        std::uint64_t payload_off = 0;
        if (rec.data_size > 0 && !resolve_payload_offset(rec, payload_off)) {
            return false;
        }

        common::create_directories(dest.parent());
        bool ok = false;
        {
            common::wo_std_file_stream wf(dest, true);
            if (!wf.valid()) {
                return false;
            }
            if (rec.data_size == 0) {
                return true;
            }

            if (rec.compression_method == kZipMethodStore) {
                std::vector<std::uint8_t> buf(std::min<std::size_t>(
                    65536, static_cast<std::size_t>(std::max<std::uint64_t>(1, rec.data_size))));
                std::uint64_t left = rec.data_size;
                std::uint64_t off = payload_off;
                uLong crc = 0;
                ok = true;
                while (left > 0) {
                    const std::size_t take = static_cast<std::size_t>(std::min<std::uint64_t>(left, buf.size()));
                    if (read_at(off, buf.data(), take) != take || wf.write(buf.data(), take) != take) {
                        ok = false;
                        break;
                    }
                    if (format_ == rofs_archive_format::pkzip) {
                        crc = ::crc32(crc, buf.data(), static_cast<uInt>(take));
                    }
                    off += take;
                    left -= take;
                }
                if (ok && format_ == rofs_archive_format::pkzip && static_cast<std::uint32_t>(crc) != rec.crc32) {
                    ok = false;
                }
            } else if (rec.compression_method == kZipMethodDeflate) {
                z_stream zs{};
                if (inflateInit2(&zs, -MAX_WBITS) == Z_OK) {
                    std::vector<std::uint8_t> in_buf(std::min<std::size_t>(
                        65536, static_cast<std::size_t>(std::max<std::uint64_t>(1, rec.compressed_size))));
                    std::vector<std::uint8_t> out_buf(std::min<std::size_t>(
                        65536, static_cast<std::size_t>(std::max<std::uint64_t>(1, rec.data_size))));
                    std::uint64_t comp_left = rec.compressed_size;
                    std::uint64_t comp_off = payload_off;
                    std::uint64_t total_out = 0;
                    uLong crc = 0;
                    int zret = Z_OK;
                    bool failed = false;

                    while (zret != Z_STREAM_END) {
                        if (zs.avail_in == 0) {
                            if (comp_left == 0) {
                                failed = true;
                                break;
                            }
                            const std::size_t take = static_cast<std::size_t>(std::min<std::uint64_t>(comp_left, in_buf.size()));
                            if (read_at(comp_off, in_buf.data(), take) != take) {
                                failed = true;
                                break;
                            }
                            comp_off += take;
                            comp_left -= take;
                            zs.next_in = in_buf.data();
                            zs.avail_in = static_cast<uInt>(take);
                        }

                        zs.next_out = out_buf.data();
                        zs.avail_out = static_cast<uInt>(out_buf.size());
                        zret = inflate(&zs, Z_NO_FLUSH);
                        const std::size_t produced = out_buf.size() - zs.avail_out;
                        if (produced > 0) {
                            if (produced > rec.data_size - total_out || wf.write(out_buf.data(), produced) != produced) {
                                failed = true;
                                break;
                            }
                            crc = ::crc32(crc, out_buf.data(), static_cast<uInt>(produced));
                            total_out += produced;
                        }
                        if (zret != Z_OK && zret != Z_STREAM_END) {
                            failed = true;
                            break;
                        }
                    }
                    inflateEnd(&zs);
                    ok = !failed && total_out == rec.data_size && static_cast<std::uint32_t>(crc) == rec.crc32;
                }
            }
        }

        if (!ok) {
            common::remove(dest);
        }
        return ok;
    }
}
