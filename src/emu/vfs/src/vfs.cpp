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

#include <common/algorithm.h>
#include <common/cvt.h>
#include <common/crypt.h>
#include <common/fileutils.h>
#include <common/log.h>
#include <common/path.h>
#include <common/platform.h>
#include <common/wildcard.h>

#include <loader/rom.h>
#include <mem/mem.h>
#include <mem/ptr.h>
#include <vfs/journal.h>
#include <vfs/rpkg_archive.h>
#include <vfs/vfs.h>

#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cwctype>
#include <iostream>
#include <map>
#include <mutex>
#include <stack>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include <string.h>

#if !EKA2L1_PLATFORM(WIN32)
#include <fcntl.h>
#include <unistd.h>
#endif

namespace eka2l1 {
    namespace {
        std::atomic<std::uint32_t> g_vfs_write_seq{ 0 };
    }

    std::uint32_t get_vfs_write_seq() {
        return g_vfs_write_seq.load(std::memory_order_acquire);
    }

    void notify_vfs_write() {
        g_vfs_write_seq.fetch_add(1, std::memory_order_release);
    }
    file::file(const std::uint32_t attrib)
        : io_component(io_component_type::file, attrib) {
    }

    drive::drive(const std::uint32_t attrib)
        : io_component(io_component_type::drive, attrib) {
    }

    directory::directory(const std::uint32_t attrib)
        : io_component(io_component_type::dir, attrib) {
    }

    bool file::flush() {
        return true;
    }

    std::size_t file::read_file(const std::uint64_t offset, void *buf, std::uint32_t size,
        std::uint32_t count) {
        const std::uint64_t last_offset = tell();

        seek(offset, file_seek_mode::beg);
        const std::size_t byte_readed = read_file(buf, size, count);

        seek(last_offset, file_seek_mode::beg);

        return byte_readed;
    }

    // Class for some one want to access rom
    struct rom_file : public file {
        loader::rom_entry file;
        loader::rom *parent;

        uint64_t crr_pos;
        std::mutex mut;

        memory_system *mem;

        std::uint8_t *file_ptr;
        guest_path input_path;

        explicit rom_file(memory_system *mem, loader::rom *supreme_mother, loader::rom_entry entry,
            const guest_path &inpp)
            : parent(supreme_mother)
            , file(entry)
            , mem(mem)
            , file_ptr(nullptr)
            , input_path(inpp) {
            crr_pos = 0;
        }

        uint64_t size() const override {
            return file.size;
        }

        bool valid() override {
            return crr_pos < file.size;
        }

        size_t read_file(void *data, uint32_t size, uint32_t count) override {
            if (!mem || crr_pos >= file.size) {
                return 0;
            }
            const std::uint64_t will_read = std::min(static_cast<std::uint64_t>(count) * size, file.size - crr_pos);
            if (will_read == 0) {
                return 0;
            }
            const address read_addr = static_cast<address>(file.address_lin + crr_pos);
            if (!mem->ensure_rom_range(read_addr, static_cast<std::size_t>(will_read))) {
                return 0;
            }
            std::uint8_t *src = ptr<std::uint8_t>(read_addr).get(mem);
            if (!src) {
                return 0;
            }
            memcpy(data, src, static_cast<std::size_t>(will_read));

            crr_pos += will_read;

            return static_cast<size_t>(will_read);
        }

        int file_mode() const override {
            return READ_MODE;
        }

        size_t write_file(const void *data, uint32_t size, uint32_t count) override {
            LOG_ERROR(VFS, "Can't write into ROM!");
            return -1;
        }

        std::uint64_t seek(std::int64_t seek_off, file_seek_mode where) override {
            if (where == file_seek_mode::beg || where == file_seek_mode::address) {
                if (seek_off < 0) {
                    LOG_ERROR(VFS, "Attempting to seek set with negative offset ({})", seek_off);
                    return 0xFFFFFFFFFFFFFFFF;
                }

                crr_pos = seek_off;
            } else if (where == file_seek_mode::crr) {
                if (crr_pos + seek_off < 0) {
                    LOG_ERROR(VFS, "Attempting to seek current with offset that makes file pointer negative ({})", seek_off);
                    return 0xFFFFFFFFFFFFFFFF;
                }

                crr_pos += seek_off;
            } else {
                if (crr_pos + size() + seek_off < 0) {
                    LOG_ERROR(VFS, "Attempting to seek end with offset that makes file pointer negative ({})", seek_off);
                    return 0xFFFFFFFFFFFFFFFF;
                }

                crr_pos = size() + seek_off;
            }

            if (where == file_seek_mode::address) {
                return file.address_lin + crr_pos;
            }

            return crr_pos;
        }

        std::uint64_t last_modify_since_0ad() override {
            if (parent->header.rom_base == loader::EKA1_ROM_BASE) {
                return parent->header.eka1_diff0.time;
            }

            return parent->header.eka2_diff0.time;
        }

        std::string get_error_descriptor() override {
            return "no";
        }

        bool is_in_rom() const override {
            return true;
        }

        address rom_address() const override {
            return file.address_lin;
        }

        uint64_t tell() override {
            return crr_pos;
        }

        guest_path file_name() const override {
            return input_path;
        }

        bool close() override {
            return true;
        }

        bool resize(const std::size_t new_size) override {
            return false;
        }
    };

    struct physical_file : public file {
        FILE *file;

        guest_path input_name;
        host_path physical_path;

        int fmode;

        bool closed;

        const char *translate_mode(int mode, const bool reopen = false) {
            if (mode & READ_MODE) {
                if (mode & BIN_MODE) {
                    if (mode & WRITE_MODE) {
                        return "rb+";
                    }

                    return "rb";
                } else if (mode & WRITE_MODE) {
                    return "r+";
                }

                return "r";
            } else if (mode & WRITE_MODE) {
                if (mode & BIN_MODE) {
                    if (reopen)
                        return "rb+";
                    else
                        return "wb+";
                }

                if (reopen)
                    return "r+";
                else
                    return "w+";
            } else if (mode & APPEND_MODE) {
                if (mode & BIN_MODE) {
                    return "ab+";
                }

                return "a";
            }

            return "";
        }

        const char16_t *translate_mode16(int mode, const bool reopen = false) {
            if (mode & READ_MODE) {
                if (mode & BIN_MODE) {
                    if (mode & WRITE_MODE) {
                        return u"rb+";
                    }

                    return u"rb";
                } else if (mode & WRITE_MODE) {
                    return u"r+";
                }

                return u"r";
            } else if (mode & WRITE_MODE) {
                if (mode & BIN_MODE) {
                    if (reopen)
                        return u"rb+";
                    else
                        return u"wb+";
                }

                if (reopen)
                    return u"r+";
                else
                    return u"w+";
            } else if (mode & APPEND_MODE) {
                if (mode & BIN_MODE) {
                    return u"ab+";
                }

                return u"a";
            }

            return u"";
        }

        const wchar_t *translate_mode_w(int mode, const bool reopen = false) {
            if (mode & READ_MODE) {
                if (mode & BIN_MODE) {
                    if (mode & WRITE_MODE) {
                        return L"rb+";
                    }

                    return L"rb";
                } else if (mode & WRITE_MODE) {
                    return L"r+";
                }

                return L"r";
            } else if (mode & WRITE_MODE) {
                if (mode & BIN_MODE) {
                    if (reopen)
                        return L"rb+";
                    else
                        return L"wb+";
                }

                if (reopen)
                    return L"r+";
                else
                    return L"w+";
            } else if (mode & APPEND_MODE) {
                if (mode & BIN_MODE) {
                    return L"ab+";
                }

                return L"a";
            }

            return L"";
        }

#define WARN_CLOSE \
    if (closed)    \
        LOG_WARN(VFS, "File {} closed but operation still continues", common::ucs2_to_utf8(input_name));

// An open that failed (or a resize that could not get its handle back) leaves
// this file without a host FILE. Fail the operation instead of handing a null
// handle to the C library, which faults inside it.
#define NO_HANDLE_RETURN(val)                                                                 \
    if (!file) {                                                                              \
        LOG_ERROR(VFS, "File {} has no host handle open", common::ucs2_to_utf8(input_name));   \
        return val;                                                                           \
    }

        physical_file(const guest_path &vfs_path, const host_path &real_path, const int mode)
            : file(nullptr) {
            init(vfs_path, real_path, mode);
        }

        ~physical_file() override {
            shutdown();
        }

        bool valid() override {
            return file && !feof(file);
        }

        // Whether the host actually handed us a file. Unlike valid() this does
        // not care about the stream position, so it can be asked right after
        // construction.
        bool is_open() const {
            return file != nullptr;
        }

        int file_mode() const override {
            return fmode;
        }

        void init(const guest_path &vfs_path, const host_path &real_path, const int mode) {
            // Disable directory check here
            closed = false;

            // Fill the descriptive members in first, so a failed open still
            // leaves a fully initialised object behind (an uninitialised fmode
            // would make the mode checks below read garbage).
            input_name = vfs_path;
            physical_path = real_path;
            fmode = mode;

            file = common::open_c_file(eka2l1::host_path{common::ucs2_to_utf8(real_path).c_str()}, translate_mode(mode));

            // LOG_TRACE(VFS, "Open with mode: {}", cmode);

            if (!file) {
                LOG_ERROR(VFS, "Can't open file: {}", common::ucs2_to_utf8(real_path));
                return;
            }
        }

        void shutdown() {
            if (file && !closed) {
                fclose(file);
            }
        }

        size_t write_file(const void *data, uint32_t size, uint32_t count) override {
            WARN_CLOSE
            NO_HANDLE_RETURN(0)

            const size_t written = fwrite(data, size, count, file) * size;
            if (written > 0) {
                notify_vfs_write();
            }
            return written;
        }

        size_t read_file(void *data, uint32_t size, uint32_t count) override {
            WARN_CLOSE
            NO_HANDLE_RETURN(0)

            return fread(data, size, count, file) * size;
        }

        std::uint64_t size() const override {
            WARN_CLOSE
            NO_HANDLE_RETURN(0)

            auto crr_pos = ftell(file);
            fseek(file, 0, SEEK_END);

            const std::uint64_t file_size = ftell(file);
            fseek(file, crr_pos, SEEK_SET);

            return file_size;
        }

        bool close() override {
            WARN_CLOSE

            if (file) {
                fclose(file);
                file = nullptr;
            }

            closed = true;

            return true;
        }

        uint64_t tell() override {
            WARN_CLOSE
            NO_HANDLE_RETURN(0)

            return ftell(file);
        }

        std::uint64_t seek(std::int64_t seek_off, file_seek_mode where) override {
            WARN_CLOSE
            NO_HANDLE_RETURN(0xFFFFFFFFFFFFFFFF)

            if (where == file_seek_mode::address) {
                return 0xFFFFFFFFFFFFFFFF;
            }

            if (where == file_seek_mode::beg) {
                if (seek_off < 0) {
                    LOG_ERROR(VFS, "Attempting to seek set with negative offset ({})", seek_off);
                    return 0xFFFFFFFFFFFFFFFF;
                }

                fseek(file, static_cast<long>(seek_off), SEEK_SET);
            } else if (where == file_seek_mode::crr) {
                fseek(file, static_cast<long>(seek_off), SEEK_CUR);
            } else {
                fseek(file, static_cast<long>(seek_off), SEEK_END);
            }

            return ftell(file);
        }

        guest_path file_name() const override {
            WARN_CLOSE

            return input_name;
        }

        bool flush() override {
            WARN_CLOSE
            NO_HANDLE_RETURN(false)

            if (!(fmode & WRITE_MODE)) {
                // Undefined behaviour on all platforms.
                // On Linux errno is set to EBADF but we dont want to handle
                // platform-specific here.
                return true;
            }

            return (fflush(file) == 0);
        }

        bool resize(const std::size_t new_size) override {
            if (!(fmode & WRITE_MODE)) {
                return false;
            }

            NO_HANDLE_RETURN(false)

            // Temporary close the file to let resize function works.
            const std::uint64_t saved_pos = tell();
            fclose(file);
            file = nullptr;

            int err_code = common::resize(eka2l1::host_path{common::ucs2_to_utf8(physical_path)}, new_size);

            // Reopen the file again...
#if EKA2L1_PLATFORM(WIN32)
            _wfopen_s(&file, common::ucs2_to_wstr(physical_path.utf16()).c_str(), translate_mode_w(fmode, true));
#else
            file = fopen(common::ucs2_to_utf8(physical_path).c_str(), translate_mode(fmode, true));
#endif

            if (!file) {
                // The reopen can fail for reasons outside our control (the host
                // is out of descriptors, the file disappeared under us, ...).
                // Stay handle-less: every other operation now fails cleanly
                // instead of faulting on a null FILE inside the C library.
                LOG_ERROR(VFS, "Can't reopen file {} after resize", common::ucs2_to_utf8(physical_path));
                return false;
            }

            fseek(file, static_cast<long>(saved_pos), SEEK_SET);

            if (err_code == 0) {
                notify_vfs_write();
            }

            return (err_code != 0) ? false : true;
        }

        std::uint64_t last_modify_since_0ad() override {
            return common::get_last_modifiy_since_ad(eka2l1::host_path::from_utf16(physical_path.utf16()));
        }

        std::string get_error_descriptor() override {
            return "no";
        }

        bool is_in_rom() const override {
            return false;
        }

        address rom_address() const override {
            return 0;
        }
    };

    /* DIRECTORY VFS */
    class physical_directory : public directory {
        guest_path vir_path;

        std::unique_ptr<common::dir_iterator> iterator;
        common::dir_entry entry;

        std::optional<entry_info> peek_info;
        bool peeking;
        bool is_root;

        epoc::uid_type utype;
        abstract_file_system *inst;

    public:
        physical_directory(abstract_file_system *inst, const host_path &phys_path,
            const guest_path &vir_path, const std::string &filter, epoc::uid_type type,
            const std::uint32_t attrib)
            : directory(attrib)
            , vir_path(vir_path)
            , utype(type)
            , inst(inst)
            , peeking(false)
            , is_root(false) {
            iterator = common::make_directory_iterator(phys_path, filter);
            if (!iterator) {
                LOG_ERROR(VFS, "Unable to open directory {}", phys_path);
                return;
            }
            iterator->detail = true;
            is_root = eka2l1::relative_path(vir_path).empty();
        }

        std::optional<entry_info> get_next_entry() override {
            if (peeking) {
                peeking = false;
                return peek_info;
            }

            while (true) {
                if (!iterator->is_valid()) {
                    return std::optional<entry_info>{};
                }

                host_path name;
                int error_code = iterator->next_entry(entry);

                if (error_code != 0) {
                    return std::optional<entry_info>{};
                }

                if ((entry.name == ".") || (entry.name == "..")) {
                    continue;
                }

                name = entry.name;

                if (attribute != io_attrib_none) {
                    if (!(attribute & io_attrib_include_dir) && entry.type == common::FILE_DIRECTORY) {
                        continue;
                    }

                    if (!(attribute & io_attrib_include_file) && entry.type == common::FILE_REGULAR) {
                        continue;
                    }
                }

                const guest_path path_to_retinfo = vir_path / guest_path::from_utf8(name.utf8());
                std::optional<entry_info> info = inst->get_entry_info(path_to_retinfo);

                if (info.has_value()) {
                    if ((info->type == io_component_type::file) && (attribute & io_attrib_allow_uid)
                        && (utype.uid1 || utype.uid2 || utype.uid3)) {
                        std::array<std::uint32_t, 4> checked_uid{};
                        common::ro_std_file_stream temp_file_holder(eka2l1::host_path{eka2l1::add_path(iterator->dir_name, entry.name)}, true);
                        if (temp_file_holder.read(checked_uid.data(), sizeof(checked_uid)) != sizeof(checked_uid)
                            || crypt::calculate_checked_uid_checksum(checked_uid.data()) != checked_uid[3]) {
                            continue;
                        }
                        if ((utype.uid1 && utype.uid1 != checked_uid[0])
                            || (utype.uid2 && utype.uid2 != checked_uid[1])
                            || (utype.uid3 && utype.uid3 != checked_uid[2])) {
                            continue;
                        }
                    }

                    // Symbian usually sensitive about null terminator.
                    // It's best not include them.
                    if (info->name.back() == '\0') {
                        info->name.erase(info->name.length() - 1);
                    }

                    if (info->full_path.back() == '\0') {
                        info->full_path.erase(info->full_path.length() - 1);
                    }

                    return info.value();
                }
            }

            return std::optional<entry_info>{};
        }

        std::optional<entry_info> peek_next_entry() override {
            if (!peeking) {
                peek_info = get_next_entry();
                peeking = true;
            }

            return peek_info;
        }
    };

    class physical_file_system : public abstract_file_system {
        std::mutex fs_mutex;
        std::unique_ptr<common::directory_watcher> watcher_;

    protected:
        std::string firmcode;
        epocver ver;

        std::int32_t path_stack_level(const guest_path &vert_path) {
            if (vert_path.empty()) {
                return false;
            }

            eka2l1::path_iterator_16 iterator(vert_path.utf16());
            std::int32_t size_stack = 0;

            iterator++;

            std::vector<std::string> components;

            for (; iterator; iterator++) {
                const guest_path ite_value(*iterator);
                if (ite_value == u"..") {
                    size_stack--;
                } else if (ite_value != u".") {
                    size_stack++;
                }

                if (size_stack < 0) {
                    return size_stack;
                }
            }

            return size_stack;
        }

        // Use a flat array for drive mapping
        std::array<std::pair<drive, bool>, drive_z + 1> mappings;
        std::map<drive_number, std::vector<std::int64_t>> watches;

        constexpr char drive_number_to_ascii(const drive_number drv) {
            return static_cast<char>(drv) + 0x61;
        }

        constexpr drive_number ascii_to_drive_number(const char c) {
            return static_cast<drive_number>(c - 0x61);
        }

        bool do_mount(const drive_number drv, const drive_media media, const std::uint32_t attrib,
            const host_path &physical_path) {
            const std::lock_guard<std::mutex> guard(fs_mutex);

            if (mappings[static_cast<int>(drv)].second) {
                return false;
            }

            drive &map_drive = mappings[static_cast<int>(drv)].first;

            map_drive.attribute = attrib;
            map_drive.type = io_component_type::drive;
            map_drive.drive_name = guest_path(std::u16string{char16_t(drive_number_to_ascii(drv)), u':'});
            map_drive.media_type = media;
            map_drive.real_path = physical_path;

            if (!eka2l1::is_separator(map_drive.real_path.back())) {
                map_drive.real_path += eka2l1::get_separator(false);
            }

            // Mark as mapped
            mappings[static_cast<int>(drv)].second = true;

            return true;
        }

        std::optional<host_path> get_real_physical_path(const guest_path &vert_path, bool *is_root = nullptr) {
            const std::int32_t stack_level = path_stack_level(vert_path);

            if (stack_level < 0) {
                return std::nullopt;
            }

            if (is_root) {
                *is_root = (stack_level == 0);
            }

            const guest_path root = vert_path.root_name();
            guest_path vert_path_copy = vert_path;

            if (root.empty()) {
                return std::nullopt;
            }

            const char root_letter = static_cast<char>(std::towlower(root[0]));

            // root_name only looks for a ':', so this is not necessarily a drive letter. Anything
            // else would index the mappings array out of bounds.
            if ((root_letter < 'a') || (root_letter > 'z') || !mappings[ascii_to_drive_number(root_letter)].second) {
                return std::nullopt;
            }

            drive &drv = mappings[ascii_to_drive_number(root_letter)].first;
            host_path map_path = drv.real_path;

            if (!eka2l1::is_separator(static_cast<char>(map_path.back()))) {
                map_path += eka2l1::get_separator();
            }

            if (drv.media_type == drive_media::rom) {
                if (firmcode.empty()) {
                    LOG_ERROR(VFS, "IO error: No device has been set for the emulator.");
                    return std::nullopt;
                }

                map_path /= host_path(common::lowercase_string(firmcode));
            }

            if (static_cast<int>(ver) >= static_cast<int>(epocver::eka2)) {
                if (vert_path_copy.substr(2, 12) == u"\\system\\libs") {
                    vert_path_copy.replace(2, 12, u"\\sys\\bin");
                } else if (vert_path_copy.substr(2, 16) == u"\\system\\programs") {
                    vert_path_copy.replace(2, 16, u"\\sys\\bin");
                }
            }

            const guest_path vert_path_no_root = vert_path_copy.substr(root.size());
            const host_path exact_path = map_path / host_path::from_utf16(vert_path_no_root.utf16());
            if (common::exists(eka2l1::host_path{common::ucs2_to_utf8(exact_path)})) {
                return exact_path;
            }

            // Symbian file systems are case-insensitive but case-preserving. Resolve from
            // the real entries on hosts that distinguish case instead of lowercasing the
            // guest path: directory enumeration must still return the spelling installed
            // by the application.
            return map_path.resolve_guest(vert_path_no_root);
        }

    public:
        explicit physical_file_system(epocver ver, const std::string &product_code)
            : ver(ver)
            , firmcode(product_code)
            , watcher_(nullptr) {
            for (auto &[drv, mapped] : mappings) {
                mapped = false;
            }
        }

        void set_epoc_ver(const epocver ever) override {
            ver = ever;
        }

        std::optional<host_path> get_raw_path(const guest_path &path) override {
            return get_real_physical_path(path);
        }

        bool delete_entry(const guest_path &path) override {
            std::optional<host_path> path_real = get_real_physical_path(path);

            if (!path_real) {
                return false;
            }

            const bool ok = common::remove(eka2l1::host_path{common::ucs2_to_utf8(*path_real)});
            if (ok) {
                notify_vfs_write();
            }
            return ok;
        }

        void set_product_code(const std::string &pc) override {
            firmcode = pc;
        }

        bool exists(const guest_path &path) override {
            std::optional<host_path> real_path = get_real_physical_path(path);
            return real_path ? common::exists(eka2l1::host_path{common::ucs2_to_utf8(*real_path)}) : false;
        }

        bool replace(const guest_path &old_path, const guest_path &new_path) override {
            std::optional<host_path> old_path_real = get_real_physical_path(old_path);
            std::optional<host_path> new_path_real = get_real_physical_path(new_path);

            if (!old_path_real || !new_path_real) {
                return false;
            }

            const bool ok = common::move_file(eka2l1::host_path{common::ucs2_to_utf8(*old_path_real)},
                eka2l1::host_path{common::ucs2_to_utf8(*new_path_real)});
            if (ok) {
                notify_vfs_write();
            }
            return ok;
        }

        bool create_directories(const guest_path &path) override {
            std::optional<host_path> real_path = get_real_physical_path(path);

            if (!real_path) {
                return false;
            }

            common::create_directories(eka2l1::host_path{common::ucs2_to_utf8(*real_path)});
            notify_vfs_write();
            return true;
        }

        bool create_directory(const guest_path &path) override {
            std::optional<host_path> real_path = get_real_physical_path(path);

            if (!real_path) {
                return false;
            }

            common::create_directory(eka2l1::host_path{common::ucs2_to_utf8(*real_path)});
            notify_vfs_write();

            return true;
        }

        bool mount_volume_from_path(const drive_number drv, const drive_media media, const std::uint32_t attrib,
            const host_path &physical_path) override {
            if (media == drive_media::rom) {
                return false;
            }

            return do_mount(drv, media, attrib, physical_path);
        }

        bool unmount(const drive_number drv) override {
            if (mappings[static_cast<int>(drv)].second) {
                mappings[static_cast<int>(drv)].second = false;

                for (auto &watch_handle : watches[drv]) {
                    if (watcher_) {
                        watcher_->unwatch(static_cast<std::int32_t>(watch_handle));
                    }
                }

                watches[drv].clear();
                return true;
            }

            return false;
        }

        std::optional<drive> get_drive_entry(const drive_number drv) override {
            if (!mappings[static_cast<int>(drv)].second) {
                return std::nullopt;
            }

            return mappings[static_cast<int>(drv)].first;
        }

        std::unique_ptr<directory> open_directory(const guest_path &path, epoc::uid_type type, const std::uint32_t attrib) override {
            guest_path vir_path = path;

            size_t pos_bs = vir_path.find_last_of(u"\\");
            size_t pos_fs = vir_path.find_last_of(u"//");

            size_t pos_check = std::string::npos;

            if (pos_bs != std::string::npos && pos_fs != std::string::npos) {
                pos_check = std::max(pos_bs, pos_fs);
            } else if (pos_bs != std::string::npos) {
                pos_check = pos_bs;
            } else if (pos_fs != std::string::npos) {
                pos_check = pos_fs;
            }

            std::string filter("*");

            // Check if there should be a filter
            if (pos_check != std::string::npos && pos_check != vir_path.length() - 1) {
                // Substring this, get the filter
                filter = common::ucs2_to_utf8(vir_path.substr(pos_check + 1, vir_path.length() - pos_check - 1));
                vir_path.erase(pos_check + 1);
            }

            bool is_root = false;
            auto new_path = get_real_physical_path(vir_path, &is_root);

            if (!new_path) {
                return std::unique_ptr<directory>(nullptr);
            }

            if (is_root) {
                vir_path = eka2l1::root_path(vir_path);
            }

            if (!common::exists(eka2l1::host_path{new_path->utf8()})) {
                return std::unique_ptr<directory>(nullptr);
            }

            return std::make_unique<physical_directory>(this, *new_path, vir_path, filter, type, attrib);
        }

        std::optional<entry_info> get_entry_info(const guest_path &path) override {
            std::optional<host_path> real_path = get_real_physical_path(path);

            if (!real_path) {
                return std::nullopt;
            }

            if (!common::exists(eka2l1::host_path{real_path->utf8()})) {
                return std::nullopt;
            }

            entry_info info;

            if (common::is_file(eka2l1::host_path{real_path->utf8()}, common::FILE_DIRECTORY)) {
                info.type = io_component_type::dir;
                info.size = 0;
            } else {
                info.type = io_component_type::file;
                info.size = common::file_size(eka2l1::host_path{real_path->utf8()});
            }

            info.last_write = common::get_last_modifiy_since_ad(eka2l1::host_path::from_utf16(real_path->utf16()));
            if (info.last_write == 0xFFFFFFFFFFFFFFFFULL) {
                info.last_write = 0;
            }

            info.full_path = path;
            info.name = path.filename();

            const guest_path root = path.root_name();
            drive &drv = mappings[ascii_to_drive_number(static_cast<char>(std::towlower(root[0])))].first;

            info.attribute = drv.attribute;

            return info;
        }

        std::unique_ptr<file> open_file(const guest_path &path, const int mode) override {
            const guest_path &root = eka2l1::root_name(path, true);

            if (!root.empty()) {
                const drive_number drv = char16_to_drive(root.lookup_key()[0]);

                if (!mappings[static_cast<int>(drv)].second) {
                    return nullptr;
                }

                if ((mode & (WRITE_MODE | APPEND_MODE)) && (mappings[static_cast<int>(drv)].first.attribute & io_attrib_write_protected)) {
                    LOG_ERROR(VFS, "Request to open {} with write mode, but the drive is write-protected!",
                        common::ucs2_to_utf8(path));

                    return nullptr;
                }
            }

            std::optional<host_path> real_path = get_real_physical_path(path);

            if (!real_path) {
                return nullptr;
            }

            if (!(mode & WRITE_MODE) && (!common::exists(eka2l1::host_path{real_path->utf8()}) || common::is_file(eka2l1::host_path{real_path->utf8()}, common::FILE_DIRECTORY))) {
                return nullptr;
            }

            auto opened = std::make_unique<physical_file>(path, *real_path, mode);

            if (!opened->is_open()) {
                // The host refused to give us a handle. Report the file as not
                // openable, so the caller answers the guest with an error
                // instead of getting a file object with nothing behind it.
                return nullptr;
            }

            if (mode & (WRITE_MODE | APPEND_MODE)) {
                notify_vfs_write();
            }

            return opened;
        }

        std::int64_t watch_directory(const guest_path &path, common::directory_watcher_callback callback,
            void *callback_userdata, const std::uint32_t filters) override {
            const std::optional<host_path> real_path = get_raw_path(path);

            if (!real_path.has_value()) {
                return -1;
            }

            const guest_path root = path.root_name();
            const drive_number drv = char16_to_drive(root.lookup_key()[0]);

            if (!watcher_) {
                watcher_ = std::make_unique<common::directory_watcher>();
            }

            const std::int64_t handle = watcher_->watch(real_path.value(), callback, callback_userdata, filters);
            if (handle < 0) {
                return handle;
            }

            watches[drv].push_back(handle);
            return handle;
        }

        bool unwatch_directory(const std::int64_t handle) override {
            if (!watcher_) {
                return false;
            }

            if (watcher_->unwatch(static_cast<std::int32_t>(handle))) {
                for (auto &[drive, watch_array] : watches) {
                    auto ite = std::find(watch_array.begin(), watch_array.end(), handle);
                    if (ite != watch_array.end()) {
                        watch_array.erase(ite);
                    }
                }

                return true;
            }

            return false;
        }

        void validate_for_host() override {
            // Case-sensitive hosts are handled at lookup time. Rewriting a mounted tree
            // loses the spelling that Symbian directory enumeration is required to keep.
        }
    };

    namespace {
        std::string ascii_lower_str(const std::string &in) {
            std::string out = in;
            for (char &c : out) {
                if (c >= 'A' && c <= 'Z') {
                    c = static_cast<char>(c - 'A' + 'a');
                }
            }
            return out;
        }

        bool wildcard_match_ci(const std::string &text, const std::string &pattern) {
            if (pattern.empty() || pattern == "*") {
                return true;
            }
            std::size_t ti = 0, pi = 0;
            std::size_t star_idx = std::string::npos;
            std::size_t match_idx = 0;
            while (ti < text.size()) {
                if (pi < pattern.size() && (pattern[pi] == '?'
                        || std::tolower(static_cast<unsigned char>(pattern[pi]))
                            == std::tolower(static_cast<unsigned char>(text[ti])))) {
                    ++ti;
                    ++pi;
                } else if (pi < pattern.size() && pattern[pi] == '*') {
                    star_idx = pi++;
                    match_idx = ti;
                } else if (star_idx != std::string::npos) {
                    pi = star_idx + 1;
                    ti = ++match_idx;
                } else {
                    return false;
                }
            }
            while (pi < pattern.size() && pattern[pi] == '*') {
                ++pi;
            }
            return pi == pattern.size();
        }
        std::optional<host_path> read_path_pointer_file(const host_path &pointer_path) {
            if (!common::exists(pointer_path)) {
                return std::nullopt;
            }
            common::ro_std_file_stream stream(pointer_path, true);
            if (!stream.valid()) {
                return std::nullopt;
            }
            const std::uint64_t sz = stream.size();
            if (sz == 0 || sz > 4096) {
                return std::nullopt;
            }
            std::string target(static_cast<std::size_t>(sz), '\0');
            if (stream.read(target.data(), target.size()) != target.size()) {
                return std::nullopt;
            }
            while (!target.empty()
                && (target.back() == '\n' || target.back() == '\r' || target.back() == ' ' || target.back() == '\t')) {
                target.pop_back();
            }
            if (target.empty()) {
                return std::nullopt;
            }
            return host_path(target);
        }
    }

    struct rpkg_file : public file {
        std::shared_ptr<rpkg_archive> archive_;
        rpkg_entry_record rec_;
        guest_path input_name_;
        std::uint64_t payload_offset_ = 0;
        bool payload_valid_ = false;
        std::shared_ptr<const std::vector<std::uint8_t>> decompressed_;
        std::uint64_t pos_ = 0;
        bool failed_ = false;
        bool closed_ = false;

        rpkg_file(std::shared_ptr<rpkg_archive> archive, rpkg_entry_record rec, const guest_path &inpp)
            : archive_(std::move(archive))
            , rec_(std::move(rec))
            , input_name_(inpp) {
            if (archive_ && rec_.compression_method == 0) {
                payload_valid_ = archive_->resolve_payload_offset(rec_, payload_offset_);
                if (!payload_valid_) {
                    failed_ = true;
                }
            }
        }

        std::uint64_t size() const override {
            return rec_.data_size;
        }

        bool valid() override {
            return !closed_ && !failed_ && archive_ && pos_ < rec_.data_size;
        }

        int file_mode() const override {
            return READ_MODE | BIN_MODE;
        }

        std::size_t read_file(void *data, std::uint32_t size, std::uint32_t count) override {
            if (closed_ || failed_ || !archive_ || pos_ >= rec_.data_size || size == 0 || count == 0) {
                return 0;
            }
            const std::uint64_t want = std::min<std::uint64_t>(
                static_cast<std::uint64_t>(size) * count, rec_.data_size - pos_);
            if (rec_.compression_method == 0) {
                if (!payload_valid_) {
                    failed_ = true;
                    return 0;
                }
                const std::size_t got = archive_->read_at(
                    payload_offset_ + pos_, data, static_cast<std::size_t>(want));
                pos_ += got;
                return got;
            }
            if (!decompressed_) {
                decompressed_ = archive_->read_decompressed_entry(rec_);
                if (!decompressed_ || decompressed_->size() < rec_.data_size) {
                    failed_ = true;
                    return 0;
                }
            }
            std::memcpy(data, decompressed_->data() + pos_, static_cast<std::size_t>(want));
            pos_ += want;
            return static_cast<std::size_t>(want);
        }

        std::size_t write_file(const void * /*data*/, std::uint32_t /*size*/, std::uint32_t /*count*/) override {
            LOG_ERROR(VFS, "Can't write into read-only RPKG file!");
            return 0;
        }

        std::uint64_t seek(std::int64_t seek_off, file_seek_mode where) override {
            if (closed_ || where == file_seek_mode::address) {
                return 0xFFFFFFFFFFFFFFFFULL;
            }
            std::int64_t target = 0;
            if (where == file_seek_mode::beg) {
                target = seek_off;
            } else if (where == file_seek_mode::crr) {
                target = static_cast<std::int64_t>(pos_) + seek_off;
            } else {
                target = static_cast<std::int64_t>(rec_.data_size) + seek_off;
            }
            if (target < 0) {
                return 0xFFFFFFFFFFFFFFFFULL;
            }
            pos_ = static_cast<std::uint64_t>(target);
            return pos_;
        }

        std::uint64_t tell() override {
            return pos_;
        }

        guest_path file_name() const override {
            return input_name_;
        }

        bool close() override {
            closed_ = true;
            decompressed_.reset();
            return true;
        }

        bool resize(const std::size_t /*new_size*/) override {
            return false;
        }

        std::uint64_t last_modify_since_0ad() override {
            return rec_.time;
        }

        std::string get_error_descriptor() override {
            return "no";
        }

        bool is_in_rom() const override {
            return false;
        }

        address rom_address() const override {
            return 0;
        }
    };

    class rpkg_directory : public directory {
        abstract_file_system *inst_;
        std::shared_ptr<rpkg_archive> archive_;
        guest_path vir_path_;
        std::vector<rpkg_entry_record> entries_;
        std::string filter_;
        epoc::uid_type utype_;
        std::function<bool(const std::string &)> is_raw_touched_;
        std::size_t index_ = 0;
        std::optional<entry_info> peek_info_;
        bool peeking_ = false;

    public:
        rpkg_directory(abstract_file_system *inst, std::shared_ptr<rpkg_archive> archive,
            guest_path vir_path, std::vector<rpkg_entry_record> entries, std::string filter,
            epoc::uid_type type, const std::uint32_t attrib,
            std::function<bool(const std::string &)> is_raw_touched = {})
            : directory(attrib)
            , inst_(inst)
            , archive_(std::move(archive))
            , vir_path_(std::move(vir_path))
            , entries_(std::move(entries))
            , filter_(std::move(filter))
            , utype_(type)
            , is_raw_touched_(std::move(is_raw_touched)) {
        }

        std::optional<entry_info> get_next_entry() override {
            if (peeking_) {
                peeking_ = false;
                return peek_info_;
            }
            while (index_ < entries_.size()) {
                const auto &rec = entries_[index_++];
                if (!wildcard_match_ci(rec.name, filter_)) {
                    continue;
                }
                if (attribute != io_attrib_none) {
                    if (!(attribute & io_attrib_include_dir) && rec.is_dir) {
                        continue;
                    }
                    if (!(attribute & io_attrib_include_file) && !rec.is_dir) {
                        continue;
                    }
                }
                const guest_path path_to_retinfo = vir_path_ / guest_path::from_utf8(rec.name);
                std::optional<entry_info> info = inst_->get_entry_info(path_to_retinfo);
                if (!info.has_value()) {
                    continue;
                }
                if ((info->type == io_component_type::file) && (attribute & io_attrib_allow_uid)
                    && (utype_.uid1 || utype_.uid2 || utype_.uid3)) {
                    const bool touched = is_raw_touched_ && is_raw_touched_(rec.rel_lower);
                    if (!touched && rec.uid_cached) {
                        if (!rec.has_valid_uid) {
                            continue;
                        }
                        if ((utype_.uid1 && utype_.uid1 != rec.cached_uids[0])
                            || (utype_.uid2 && utype_.uid2 != rec.cached_uids[1])
                            || (utype_.uid3 && utype_.uid3 != rec.cached_uids[2])) {
                            continue;
                        }
                    } else {
                        std::array<std::uint32_t, 4> checked_uid{};
                        bool read_ok = false;
                        if (rec.in_archive && !touched && archive_ && rec.data_size >= sizeof(checked_uid)) {
                            read_ok = archive_->read_entry_prefix(rec, checked_uid.data(), sizeof(checked_uid));
                        } else if (auto f = inst_->open_file(path_to_retinfo, READ_MODE | BIN_MODE)) {
                            read_ok = f->read_file(checked_uid.data(), 1, sizeof(checked_uid)) == sizeof(checked_uid);
                        }
                        if (!read_ok || crypt::calculate_checked_uid_checksum(checked_uid.data()) != checked_uid[3]) {
                            continue;
                        }
                        if ((utype_.uid1 && utype_.uid1 != checked_uid[0])
                            || (utype_.uid2 && utype_.uid2 != checked_uid[1])
                            || (utype_.uid3 && utype_.uid3 != checked_uid[2])) {
                            continue;
                        }
                    }
                }
                if (!info->name.empty() && info->name.back() == '\0') {
                    info->name.erase(info->name.length() - 1);
                }
                if (!info->full_path.empty() && info->full_path.back() == '\0') {
                    info->full_path.erase(info->full_path.length() - 1);
                }
                return info;
            }
            return std::nullopt;
        }

        std::optional<entry_info> peek_next_entry() override {
            if (!peeking_) {
                peek_info_ = get_next_entry();
                peeking_ = true;
            }
            return peek_info_;
        }
    };

    class rom_file_system : public physical_file_system {
        loader::rom *rom_cache;
        memory_system *mem;
        std::shared_ptr<rpkg_archive> rpkg_;
        drive_number rpkg_drive_ = drive_z;
        mutable std::mutex rpkg_mat_mutex_;
        std::unordered_set<std::string> raw_path_touched_;

        bool normalize_rom_rel_path(const guest_path &vert_path, std::string &rel_lower, std::string &rel_orig,
            bool *is_root = nullptr) const {
            if (vert_path.empty()) {
                return false;
            }
            const guest_path root = vert_path.root_name();
            if (root.empty()) {
                return false;
            }
            const char root_letter = static_cast<char>(std::towlower(root[0]));
            if ((root_letter < 'a') || (root_letter > 'z')) {
                return false;
            }
            const int drv_idx = root_letter - 'a';
            if (!mappings[drv_idx].second || mappings[drv_idx].first.media_type != drive_media::rom) {
                return false;
            }

            std::vector<std::string> parts;
            eka2l1::path_iterator_16 ite(vert_path.utf16());
            ite++; // skip drive root
            for (; ite; ite++) {
                const std::string comp = common::ucs2_to_utf8(*ite);
                if (comp.empty() || comp == ".") {
                    continue;
                }
                if (comp == "..") {
                    if (parts.empty()) {
                        return false;
                    }
                    parts.pop_back();
                } else {
                    parts.push_back(comp);
                }
            }

            if (static_cast<int>(ver) >= static_cast<int>(epocver::eka2) && parts.size() >= 2
                && ascii_lower_str(parts[0]) == "system") {
                const std::string second = ascii_lower_str(parts[1]);
                if (second == "libs" || second == "programs") {
                    parts[0] = "sys";
                    parts[1] = "bin";
                }
            }

            if (is_root) {
                *is_root = parts.empty();
            }
            rel_orig.clear();
            rel_lower.clear();
            for (std::size_t i = 0; i < parts.size(); ++i) {
                if (i > 0) {
                    rel_orig.push_back('/');
                    rel_lower.push_back('/');
                }
                rel_orig += parts[i];
                rel_lower += ascii_lower_str(parts[i]);
            }
            return true;
        }

        guest_path build_normalized_guest_path(const guest_path &orig_path, const std::string &rel_orig) const {
            std::string root_utf8 = orig_path.root_name().utf8();
            if (root_utf8.empty()) {
                root_utf8 = "Z:";
            }
            std::string out = root_utf8 + "\\";
            for (const char c : rel_orig) {
                out.push_back(c == '/' ? '\\' : c);
            }
            return guest_path::from_utf8(out);
        }

        const loader::rom_dir *find_rom_dir(const std::string &rel_lower, std::string *canonical_rel_out = nullptr) const {
            if (!rom_cache || rom_cache->root.root_dirs.empty()) {
                return nullptr;
            }
            const loader::rom_dir *cur = &(rom_cache->root.root_dirs[0].dir);
            if (canonical_rel_out) {
                canonical_rel_out->clear();
            }
            if (rel_lower.empty()) {
                return cur;
            }

            std::size_t pos = 0;
            while (pos < rel_lower.size()) {
                const std::size_t slash = rel_lower.find('/', pos);
                const std::string comp = (slash == std::string::npos)
                    ? rel_lower.substr(pos)
                    : rel_lower.substr(pos, slash - pos);
                if (!comp.empty()) {
                    const guest_path target = guest_path::from_utf8(comp);
                    auto it = std::lower_bound(cur->subdirs.begin(), cur->subdirs.end(), target,
                        [](const loader::rom_dir &lhs, const guest_path &rhs) {
                            return guest_path(lhs.name) < rhs;
                        });
                    if (it != cur->subdirs.end() && guest_path(it->name) == target) {
                        cur = &(*it);
                    } else {
                        // Fallback linear scan in case a synthetic ROM dir was not pre-sorted.
                        const loader::rom_dir *found = nullptr;
                        for (const auto &sub : cur->subdirs) {
                            if (guest_path(sub.name) == target) {
                                found = &sub;
                                break;
                            }
                        }
                        if (!found) {
                            return nullptr;
                        }
                        cur = found;
                    }
                    if (canonical_rel_out) {
                        if (!canonical_rel_out->empty()) {
                            canonical_rel_out->push_back('/');
                        }
                        *canonical_rel_out += common::ucs2_to_utf8(cur->name);
                    }
                }
                if (slash == std::string::npos) {
                    break;
                }
                pos = slash + 1;
            }
            return cur;
        }

        const loader::rom_entry *find_rom_file_entry(const std::string &rel_lower, std::string *canonical_rel_out = nullptr) const {
            if (rel_lower.empty() || !rom_cache || rom_cache->root.root_dirs.empty()) {
                return nullptr;
            }
            const std::size_t slash = rel_lower.rfind('/');
            const std::string parent_lower = (slash == std::string::npos) ? std::string() : rel_lower.substr(0, slash);
            const std::string leaf = (slash == std::string::npos) ? rel_lower : rel_lower.substr(slash + 1);
            if (leaf.empty()) {
                return nullptr;
            }
            std::string parent_canon;
            const loader::rom_dir *dir = find_rom_dir(parent_lower, canonical_rel_out ? &parent_canon : nullptr);
            if (!dir) {
                return nullptr;
            }
            const guest_path target = guest_path::from_utf8(leaf);
            const loader::rom_entry *found = nullptr;
            auto it = std::lower_bound(dir->entries.begin(), dir->entries.end(), target,
                [](const loader::rom_entry &lhs, const guest_path &rhs) {
                    return guest_path(lhs.name) < rhs;
                });
            if (it != dir->entries.end() && !it->dir && !(it->attrib & 0x10) && guest_path(it->name) == target) {
                found = &(*it);
            } else {
                for (const auto &ent : dir->entries) {
                    if (!ent.dir && !(ent.attrib & 0x10) && guest_path(ent.name) == target) {
                        found = &ent;
                        break;
                    }
                }
            }
            if (found && canonical_rel_out) {
                const std::string ent_name = common::ucs2_to_utf8(found->name);
                *canonical_rel_out = parent_canon.empty() ? ent_name : (parent_canon + "/" + ent_name);
            }
            return found;
        }

        std::uint64_t rom_timestamp() const {
            if (!rom_cache) {
                return 0;
            }
            return (rom_cache->header.rom_base == loader::EKA1_ROM_BASE)
                ? rom_cache->header.eka1_diff0.time
                : rom_cache->header.eka2_diff0.time;
        }

        bool extract_rom_entry_to_file(const loader::rom_entry &ent, const host_path &dest) const {
            if (!mem) {
                return false;
            }
            if (ent.size > 0 && !mem->ensure_rom_range(ent.address_lin, ent.size)) {
                return false;
            }
            std::uint8_t *src = ptr<std::uint8_t>(ent.address_lin).get(mem);
            if (!src && ent.size > 0) {
                return false;
            }
            common::create_directories(dest.parent());
            bool ok = false;
            {
                common::wo_std_file_stream wf(dest, true);
                if (!wf.valid()) {
                    return false;
                }
                ok = (ent.size == 0) || (wf.write(src, ent.size) == ent.size);
            }
            if (!ok) {
                common::remove(dest);
            }
            return ok;
        }

        bool is_raw_touched(const std::string &rel_lower) const {
            std::lock_guard<std::mutex> lock(rpkg_mat_mutex_);
            return raw_path_touched_.find(rel_lower) != raw_path_touched_.end();
        }

        host_path build_physical_rom_path(const std::string &rel_orig) const {
            const drive &drv = mappings[static_cast<int>(rpkg_drive_)].first;
            host_path base = drv.real_path;
            if (!base.empty() && !eka2l1::is_separator(static_cast<char>(base.back()))) {
                base += eka2l1::get_separator();
            }
            if (!firmcode.empty()) {
                base /= host_path(common::lowercase_string(firmcode));
            }
            if (!rel_orig.empty()) {
                base /= host_path(rel_orig);
            }
            return base;
        }

    public:
        explicit rom_file_system(loader::rom *cache, memory_system *mem, epocver ver, const std::string &product_code)
            : physical_file_system(ver, product_code)
            , rom_cache(cache)
            , mem(mem) {
        }

        bool delete_entry(const guest_path &path) override {
            return false;
        }

        bool create_directories(const guest_path &path) override {
            return false;
        }

        bool create_directory(const guest_path &path) override {
            return false;
        }

        bool replace(const guest_path &old_path, const guest_path &new_path) override {
            return false;
        }

        bool install_memory(memory_system *new_mem) override {
            mem = new_mem;
            return true;
        }

        bool mount_volume_from_path(const drive_number drv, const drive_media media, const std::uint32_t attrib,
            const host_path &physical_path) override {
            if (media != drive_media::rom) {
                return false;
            }

            if (!do_mount(drv, media, attrib, physical_path)) {
                return false;
            }

            rpkg_.reset();
            {
                std::lock_guard<std::mutex> lock(rpkg_mat_mutex_);
                raw_path_touched_.clear();
            }
            rpkg_drive_ = drv;

            if (!firmcode.empty()) {
                const std::string fc_low = common::lowercase_string(firmcode);
                const host_path pointer_path{ add_path(physical_path, fc_low + ".rpkg.path") };
                if (const auto target_opt = read_path_pointer_file(pointer_path)) {
                    rpkg_ = rpkg_archive::open(*target_opt);
                    if (rpkg_) {
                        LOG_INFO(VFS, "Mounted in-place ROFS archive {} (via {}) for drive Z:", *target_opt, pointer_path);
                    }
                }
                if (!rpkg_) {
                    const host_path rpkg_file_path{ add_path(physical_path, fc_low + ".rpkg") };
                    if (common::exists(rpkg_file_path)) {
                        rpkg_ = rpkg_archive::open(rpkg_file_path);
                        if (rpkg_) {
                            LOG_INFO(VFS, "Mounted in-place ROFS archive {} for drive Z:", rpkg_file_path);
                        }
                    }
                }
                if (!rpkg_) {
                    const host_path zip_file_path{ add_path(physical_path, fc_low + ".zip") };
                    if (common::exists(zip_file_path)) {
                        rpkg_ = rpkg_archive::open(zip_file_path);
                        if (rpkg_) {
                            LOG_INFO(VFS, "Mounted in-place ROFS ZIP archive {} for drive Z:", zip_file_path);
                        }
                    }
                }
            }

            return true;
        }

        bool unmount(const drive_number drv) override {
            if (drv == rpkg_drive_) {
                rpkg_.reset();
                std::lock_guard<std::mutex> lock(rpkg_mat_mutex_);
                raw_path_touched_.clear();
            }
            return physical_file_system::unmount(drv);
        }

        bool exists(const guest_path &path) override {
            std::string rel_lower, rel_orig;
            if (!normalize_rom_rel_path(path, rel_lower, rel_orig)) {
                return false;
            }
            if (rpkg_ && rpkg_->find_entry(rel_lower) != nullptr) {
                return true;
            }
            const guest_path phys_lookup = build_normalized_guest_path(path, rel_orig);
            if (physical_file_system::exists(phys_lookup)) {
                return true;
            }
            if (find_rom_file_entry(rel_lower) != nullptr || find_rom_dir(rel_lower) != nullptr) {
                return true;
            }
            return false;
        }

        std::optional<host_path> get_raw_path(const guest_path &path) override {
            std::string rel_lower, rel_orig;
            if (!normalize_rom_rel_path(path, rel_lower, rel_orig)) {
                return std::nullopt;
            }
            const auto *rec = rpkg_ ? rpkg_->find_entry(rel_lower) : nullptr;
            std::string rom_canon;
            const auto *rom_ent = find_rom_file_entry(rel_lower, &rom_canon);
            std::string rom_dir_canon;
            const auto *rom_d = rom_ent ? nullptr : find_rom_dir(rel_lower, &rom_dir_canon);
            if (!rpkg_ && !rom_ent && !rom_d) {
                return physical_file_system::get_raw_path(path);
            }
            std::string mat_rel = rel_orig;
            if (rec) {
                mat_rel = rec->rel_orig;
            } else if (rom_ent) {
                mat_rel = rom_canon;
            } else if (rom_d) {
                mat_rel = rom_dir_canon;
            }
            // Prefer existing case-folded physical directory casing when available so uppercase guest
            // paths never create duplicate sibling directories on case-sensitive POSIX/WasmFS.
            const guest_path canon_guest = build_normalized_guest_path(path, mat_rel);
            const auto folded_opt = physical_file_system::get_raw_path(canon_guest);
            const host_path phys = folded_opt.has_value() ? *folded_opt : build_physical_rom_path(mat_rel);
            {
                std::lock_guard<std::mutex> lock(rpkg_mat_mutex_);
                if (!common::exists(phys)) {
                    if (rec) {
                        if (!rpkg_->extract_to_file(*rec, phys)) {
                            return std::nullopt;
                        }
                    } else if (rom_ent) {
                        if (!extract_rom_entry_to_file(*rom_ent, phys) && !rel_orig.empty()) {
                            common::create_directories(phys.parent());
                        }
                    } else if (rom_d) {
                        common::create_directories(phys);
                    } else if (!rel_orig.empty()) {
                        common::create_directories(phys.parent());
                    }
                }
                raw_path_touched_.insert(rel_lower);
            }
            return phys;
        }

        abstract_file_system_err_code is_entry_in_rom(const guest_path &path) override {
            std::string rel_lower, rel_orig;
            if (!normalize_rom_rel_path(path, rel_lower, rel_orig)) {
                return abstract_file_system_err_code::no;
            }
            if (find_rom_file_entry(rel_lower) != nullptr) {
                return abstract_file_system_err_code::ok;
            }
            return abstract_file_system_err_code::no;
        }

        std::unique_ptr<file> open_file(const guest_path &path, const int mode) override {
            if (mode & WRITE_MODE) {
                LOG_ERROR(VFS, "Opening a read-only file (ROM + ROFS) with write mode");
                return nullptr;
            }

            std::string rel_lower, rel_orig;
            if (!normalize_rom_rel_path(path, rel_lower, rel_orig)) {
                return nullptr;
            }

            const guest_path phys_lookup = build_normalized_guest_path(path, rel_orig);
            const loader::rom_entry *entry = find_rom_file_entry(rel_lower);

            if (is_raw_touched(rel_lower)) {
                auto ff = physical_file_system::open_file(phys_lookup, mode);
                if (ff && (!entry || ((mode & PREFER_PHYSICAL) && (ff->size() != entry->size)))) {
                    return ff;
                }
                if (entry) {
                    return std::make_unique<rom_file>(mem, rom_cache, *entry, path);
                }
                return ff;
            }

            if (rpkg_) {
                if (const auto *rec = rpkg_->find_file(rel_lower)) {
                    if (!entry || ((mode & PREFER_PHYSICAL) && (rec->data_size != entry->size))) {
                        return std::make_unique<rpkg_file>(rpkg_, *rec, path);
                    }
                    return std::make_unique<rom_file>(mem, rom_cache, *entry, path);
                }
            }

            auto ff = physical_file_system::open_file(phys_lookup, mode);
            if (ff && (!entry || ((mode & PREFER_PHYSICAL) && (ff->size() != entry->size)))) {
                return ff;
            }

            if (entry) {
                return std::make_unique<rom_file>(mem, rom_cache, *entry, path);
            }

            return nullptr;
        }

        std::unique_ptr<directory> open_directory(const guest_path &path, epoc::uid_type type, const std::uint32_t attrib) override {
            if (!rpkg_ && (!rom_cache || rom_cache->root.root_dirs.empty())) {
                return physical_file_system::open_directory(path, type, attrib);
            }
            guest_path vir_path = path;
            const std::size_t pos_bs = vir_path.find_last_of(u"\\");
            const std::size_t pos_fs = vir_path.find_last_of(u"//");
            std::size_t pos_check = std::string::npos;
            if (pos_bs != std::string::npos && pos_fs != std::string::npos) {
                pos_check = std::max(pos_bs, pos_fs);
            } else if (pos_bs != std::string::npos) {
                pos_check = pos_bs;
            } else if (pos_fs != std::string::npos) {
                pos_check = pos_fs;
            }
            std::string filter("*");
            if (pos_check != std::string::npos && pos_check != vir_path.length() - 1) {
                filter = common::ucs2_to_utf8(vir_path.substr(pos_check + 1));
                vir_path.erase(pos_check + 1);
            }

            std::string dir_lower, dir_orig;
            bool is_root = false;
            if (!normalize_rom_rel_path(vir_path, dir_lower, dir_orig, &is_root)) {
                return nullptr;
            }
            if (is_root) {
                vir_path = eka2l1::root_path(vir_path);
            }

            const auto *rpkg_children = rpkg_ ? rpkg_->list_dir(dir_lower) : nullptr;
            const guest_path phys_lookup = build_normalized_guest_path(vir_path, dir_orig);
            const auto phys_opt = physical_file_system::get_raw_path(phys_lookup);
            const host_path phys_dir = phys_opt.has_value() ? *phys_opt : build_physical_rom_path(dir_orig);
            const bool phys_exists = common::exists(phys_dir) && common::is_dir(phys_dir);
            const loader::rom_dir *rom_d = find_rom_dir(dir_lower);

            if (!rpkg_children && !phys_exists && !rom_d) {
                return nullptr;
            }

            std::vector<rpkg_entry_record> merged;
            std::unordered_set<std::string> seen;
            if (rpkg_children) {
                merged.reserve(rpkg_children->size());
                for (const auto &c : *rpkg_children) {
                    merged.push_back(c);
                    seen.insert(ascii_lower_str(c.name));
                }
            }
            if (phys_exists) {
                if (auto dit = common::make_directory_iterator(phys_dir, "*")) {
                    dit->detail = true;
                    common::dir_entry dent;
                    while (dit->next_entry(dent) == 0) {
                        const std::string nm = dent.name.utf8();
                        if (nm == "." || nm == "..") {
                            continue;
                        }
                        const std::string nm_low = ascii_lower_str(nm);
                        if (seen.insert(nm_low).second) {
                            rpkg_entry_record extra;
                            extra.name = nm;
                            extra.rel_orig = dir_orig.empty() ? nm : (dir_orig + "/" + nm);
                            extra.rel_lower = dir_lower.empty() ? nm_low : (dir_lower + "/" + nm_low);
                            extra.is_dir = (dent.type == common::FILE_DIRECTORY);
                            extra.data_size = extra.is_dir ? 0 : common::file_size(phys_dir / dent.name);
                            extra.in_archive = false;
                            merged.push_back(std::move(extra));
                        }
                    }
                }
            }
            if (rom_d) {
                const std::uint64_t rtime = rom_timestamp();
                for (const auto &rent : rom_d->entries) {
                    const std::string nm = common::ucs2_to_utf8(rent.name);
                    if (nm.empty()) {
                        continue;
                    }
                    const std::string nm_low = ascii_lower_str(nm);
                    if (seen.insert(nm_low).second) {
                        rpkg_entry_record extra;
                        extra.name = nm;
                        extra.rel_orig = dir_orig.empty() ? nm : (dir_orig + "/" + nm);
                        extra.rel_lower = dir_lower.empty() ? nm_low : (dir_lower + "/" + nm_low);
                        extra.is_dir = (rent.attrib & 0x10) != 0 || rent.dir.has_value();
                        extra.data_size = extra.is_dir ? 0 : rent.size;
                        extra.time = rtime;
                        extra.in_archive = false;
                        if (!extra.is_dir && rom_cache && !rom_cache->entry_meta.empty()) {
                            if (rent.size == 0) {
                                extra.uid_cached = true;
                                extra.has_valid_uid = false;
                                extra.cached_uids = { 0xDEADBEEF, 0xDEADBEEF, 0xDEADBEEF };
                                extra.sid_cached = true;
                                extra.cached_sid = 0;
                            } else {
                                const auto mit = rom_cache->entry_meta.find(rent.address_lin);
                                if (mit != rom_cache->entry_meta.end()) {
                                    extra.uid_cached = true;
                                    extra.has_valid_uid = mit->second.has_valid_checked_uid;
                                    extra.cached_uids = { mit->second.uids[0], mit->second.uids[1], mit->second.uids[2] };
                                    extra.sid_cached = true;
                                    extra.cached_sid = mit->second.has_e32_sid ? mit->second.secure_id : 0;
                                }
                            }
                        }
                        merged.push_back(std::move(extra));
                    }
                }
            }

            return std::make_unique<rpkg_directory>(
                this, rpkg_, vir_path, std::move(merged), filter, type, attrib,
                [this](const std::string &rel) { return is_raw_touched(rel); });
        }

        std::optional<entry_info> get_entry_info(const guest_path &path) override {
            std::string rel_lower, rel_orig;
            if (!normalize_rom_rel_path(path, rel_lower, rel_orig)) {
                return std::nullopt;
            }

            const std::uint32_t drv_attrib = mappings[static_cast<int>(rpkg_drive_)].first.attribute;
            const guest_path phys_lookup = build_normalized_guest_path(path, rel_orig);

            if (const loader::rom_entry *entry = find_rom_file_entry(rel_lower)) {
                entry_info info;
                info.type = io_component_type::file;
                info.has_raw_attribute = true;
                info.raw_attribute = entry->attrib;
                info.size = entry->size;
                info.name = guest_path(entry->name);
                info.full_path = path;
                info.last_write = rom_timestamp();
                info.attribute = drv_attrib;
                if (rom_cache && !rom_cache->entry_meta.empty()) {
                    if (entry->size == 0) {
                        info.has_cached_uids = true;
                        info.cached_uids = { 0xDEADBEEF, 0xDEADBEEF, 0xDEADBEEF };
                        info.has_cached_sid = true;
                        info.cached_sid = 0;
                    } else {
                        const auto mit = rom_cache->entry_meta.find(entry->address_lin);
                        if (mit != rom_cache->entry_meta.end()) {
                            info.has_cached_uids = true;
                            info.cached_uids = { mit->second.uids[0], mit->second.uids[1], mit->second.uids[2] };
                            info.has_cached_sid = true;
                            info.cached_sid = mit->second.has_e32_sid ? mit->second.secure_id : 0;
                        }
                    }
                }
                return info;
            }

            if (is_raw_touched(rel_lower)) {
                if (auto phys_info = physical_file_system::get_entry_info(phys_lookup)) {
                    return phys_info;
                }
            }

            if (rpkg_) {
                if (const auto *rec = rpkg_->find_entry(rel_lower)) {
                    entry_info info;
                    info.type = rec->is_dir ? io_component_type::dir : io_component_type::file;
                    info.size = rec->is_dir ? 0 : static_cast<std::size_t>(rec->data_size);
                    info.last_write = rec->time;
                    info.full_path = path;
                    info.name = rec->name.empty() ? path.filename() : guest_path::from_utf8(rec->name);
                    info.attribute = drv_attrib;
                    if (!rec->is_dir && rec->uid_cached) {
                        info.has_cached_uids = true;
                        info.cached_uids = rec->has_valid_uid ? rec->cached_uids : std::array<std::uint32_t, 3>{ 0, 0, 0 };
                    }
                    if (!rec->is_dir && rec->sid_cached) {
                        info.has_cached_sid = true;
                        info.cached_sid = rec->cached_sid;
                    }
                    return info;
                }
            }

            if (auto phys_info = physical_file_system::get_entry_info(phys_lookup)) {
                return phys_info;
            }

            if (const loader::rom_dir *rom_d = find_rom_dir(rel_lower)) {
                entry_info info;
                info.type = io_component_type::dir;
                info.has_raw_attribute = true;
                info.raw_attribute = 0x10;
                info.size = 0;
                info.name = rel_lower.empty() ? guest_path(u"") : guest_path(rom_d->name);
                info.full_path = path;
                info.last_write = rom_timestamp();
                info.attribute = drv_attrib;
                return info;
            }

            return std::nullopt;
        }

        std::optional<guest_path> find_entry_with_address(const guest_path &clue, const address addr) override {
            if (!rom_cache || rom_cache->root.root_dirs.empty()) {
                return std::nullopt;
            }
            guest_path the_base_path = clue;
            loader::rom_dir *the_base_dir = &(rom_cache->root.root_dirs[0].dir);

            if (!the_base_path.empty()) {
                the_base_dir = rom_cache->burn_tree_find_dir(clue);
            }

            if (!the_base_dir) {
                return std::nullopt;
            }

            for (const auto &entry : the_base_dir->entries) {
                if (entry.address_lin == addr) {
                    return guest_path(entry.name);
                }
            }

            return std::nullopt;
        }

        std::vector<std::string> get_accessed_archive_entries() const override {
            return rpkg_ ? rpkg_->accessed_entries() : std::vector<std::string>{};
        }
    };

    std::shared_ptr<abstract_file_system> create_physical_filesystem(const epocver ver, const std::string &product_code) {
        return std::make_unique<physical_file_system>(ver, product_code);
    }

    std::shared_ptr<abstract_file_system> create_rom_filesystem(loader::rom *rom_cache, memory_system *mem,
        const epocver ver, const std::string &product_code) {
        return std::make_unique<rom_file_system>(rom_cache, mem, ver, product_code);
    }

    io_component::io_component(io_component_type type, const std::uint32_t attrib)
        : type(type)
        , attribute(attrib) {
    }

    bool io_drive_callback_free_check_func(drive_change_callback_and_data &elem) {
        return !elem.first;
    }

    void io_drive_callback_free_func(drive_change_callback_and_data &elem) {
        elem.first = nullptr;
    }

    io_system::io_system()
        : drive_change_callbacks(io_drive_callback_free_check_func, io_drive_callback_free_func) {
        journal_ = std::make_unique<file_journal>(*this);
    }

    io_system::~io_system() {
        filesystems.clear();
    }

    std::optional<filesystem_id> io_system::add_filesystem(file_system_inst &inst) {
        const std::lock_guard<std::mutex> guard(access_lock);

        ++id_counter;

        filesystems.emplace(id_counter, inst);
        return id_counter;
    }

    /*! \brief Remove the filesystem from the IO system
    */
    bool io_system::remove_filesystem(const filesystem_id id) {
        const std::lock_guard<std::mutex> guard(access_lock);

        if (id > id_counter) {
            return false;
        }

        filesystems.erase(id);
        return true;
    }

    bool io_system::mount_physical_path(const drive_number drv, const drive_media media, const std::uint32_t attrib,
        const host_path &real_path) {
        const std::lock_guard<std::mutex> guard(access_lock);

        for (auto &[id, file_system] : filesystems) {
            if (file_system->mount_volume_from_path(drv, media, attrib, real_path)) {
                invoke_drive_change_callbacks(drv, drive_action_mount);
                return true;
            }
        }

        return false;
    }

    bool io_system::unmount(const drive_number drv) {
        const std::lock_guard<std::mutex> guard(access_lock);

        for (auto &[id, file_system] : filesystems) {
            if (file_system->unmount(drv)) {
                invoke_drive_change_callbacks(drv, drive_action_unmount);
                return true;
            }
        }

        return false;
    }

    std::optional<drive> io_system::get_drive_entry(const drive_number drv) {
        const std::lock_guard<std::mutex> guard(access_lock);

        for (auto &[id, fs] : filesystems) {
            if (auto entry = fs->get_drive_entry(drv)) {
                return entry;
            }
        }

        return std::nullopt;
    }

    std::unique_ptr<file> io_system::open_file(guest_path vir_path, int mode) {
        const std::lock_guard<std::mutex> guard(access_lock);

        for (auto &[id, fs] : filesystems) {
            if (auto f = fs->open_file(vir_path, mode)) {
                return f;
            }
        }

        return nullptr;
    }

    std::unique_ptr<directory> io_system::open_dir(guest_path vir_path, epoc::uid_type type, const std::uint32_t attrib) {
        const std::lock_guard<std::mutex> guard(access_lock);

        for (auto &[id, fs] : filesystems) {
            if (auto dir = fs->open_directory(vir_path, type, attrib)) {
                return dir;
            }
        }

        return nullptr;
    }

    bool io_system::exist(const guest_path &path) {
        const std::lock_guard<std::mutex> guard(access_lock);

        for (auto &[id, fs] : filesystems) {
            if (fs->exists(path)) {
                return true;
            }
        }

        return false;
    }

    bool io_system::rename(const guest_path &old_path, const guest_path &new_path) {
        const std::lock_guard<std::mutex> guard(access_lock);

        for (auto &[id, fs] : filesystems) {
            if (fs->replace(old_path, new_path)) {
                return true;
            }
        }

        return false;
    }

    bool io_system::delete_entry(const guest_path &path) {
        const std::lock_guard<std::mutex> guard(access_lock);

        for (auto &[id, fs] : filesystems) {
            if (fs->delete_entry(eka2l1::guest_path{path})) {
                return true;
            }
        }

        return false;
    }

    bool io_system::is_entry_in_rom(const guest_path &path) {
        const std::lock_guard<std::mutex> guard(access_lock);

        for (auto &[id, fs] : filesystems) {
            if (fs->is_entry_in_rom(path) == abstract_file_system_err_code::ok) {
                return true;
            }
        }

        return false;
    }

    bool io_system::create_directories(const guest_path &path) {
        const std::lock_guard<std::mutex> guard(access_lock);

        for (auto &[id, fs] : filesystems) {
            if (fs->create_directories(eka2l1::guest_path{path})) {
                return true;
            }
        }

        return false;
    }

    bool io_system::create_directory(const guest_path &path) {
        const std::lock_guard<std::mutex> guard(access_lock);

        for (auto &[id, fs] : filesystems) {
            if (fs->create_directory(eka2l1::guest_path{path})) {
                return true;
            }
        }

        return false;
    }

    std::optional<entry_info> io_system::get_entry_info(const guest_path &path) {
        const std::lock_guard<std::mutex> guard(access_lock);

        for (auto &[id, fs] : filesystems) {
            if (auto e = fs->get_entry_info(path)) {
                return e;
            }
        }

        return std::nullopt;
    }

    std::vector<std::string> io_system::get_accessed_rofs_entries() const {
        const std::lock_guard<std::mutex> guard(const_cast<std::mutex &>(access_lock));

        for (const auto &[id, fs] : filesystems) {
            auto entries = fs->get_accessed_archive_entries();
            if (!entries.empty()) {
                return entries;
            }
        }

        return {};
    }

    std::optional<guest_path> io_system::find_entry_with_address(const guest_path &clue, const address addr) {
        const std::lock_guard<std::mutex> guard(access_lock);

        for (auto &[id, fs] : filesystems) {
            if (auto e = fs->find_entry_with_address(clue, addr)) {
                return e;
            }
        }

        return std::nullopt;
    }

    std::optional<host_path> io_system::get_raw_path(const guest_path &path) {
        const std::lock_guard<std::mutex> guard(access_lock);

        for (auto &[id, fs] : filesystems) {
            if (auto p = fs->get_raw_path(eka2l1::guest_path{path})) {
                return p;
            }
        }

        return std::nullopt;
    }

    bool io_system::is_directory(const guest_path &path) {
        std::optional<entry_info> ent = get_entry_info(path);

        if (!ent) {
            return false;
        }

        return ent->type == io_component_type::dir;
    }

    void io_system::set_product_code(const std::string &pc) {
        const std::lock_guard<std::mutex> guard(access_lock);

        for (auto &[id, fs] : filesystems) {
            fs->set_product_code(pc);
        }
    }

    void io_system::set_epoc_ver(const epocver ver) {
        const std::lock_guard<std::mutex> guard(access_lock);

        for (auto &[id, fs] : filesystems) {
            fs->set_epoc_ver(ver);
        }
    }

    std::int64_t io_system::watch_directory(const guest_path &path, common::directory_watcher_callback callback,
        void *callback_userdata, const std::uint32_t filters) {
        const std::lock_guard<std::mutex> guard(access_lock);

        for (auto &[id, fs] : filesystems) {
            const std::int64_t result = fs->watch_directory(eka2l1::guest_path{path}, callback, callback_userdata, filters);

            if (result != -1) {
                return result | (id << 32);
            }
        }

        return -1;
    }

    bool io_system::unwatch_directory(const std::int64_t handle) {
        const std::lock_guard<std::mutex> guard(access_lock);

        const std::int32_t fs_id = static_cast<std::int32_t>(handle >> 32);
        auto fs_pair = filesystems.find(fs_id);

        if (fs_pair == filesystems.end()) {
            return false;
        }

        return fs_pair->second->unwatch_directory(handle);
    }

    void io_system::validate_for_host() {
        const std::lock_guard<std::mutex> guard(access_lock);

        for (auto &filesystem : filesystems) {
            filesystem.second->validate_for_host();
        }
    }

    bool io_system::install_memory(memory_system *mem) {
        const std::lock_guard<std::mutex> guard(access_lock);
        bool res = false;

        for (auto &filesystem : filesystems) {
            if (filesystem.second->install_memory(mem))
                res = true;
        }

        return res;
    }

    std::size_t io_system::register_drive_change_notify(drive_change_notify_callback callback, void *userdata) {
        const std::lock_guard<std::mutex> guard(access_lock);

        auto pdat = std::make_pair(callback, userdata);
        return drive_change_callbacks.add(pdat);
    }

    bool io_system::remove_drive_change_notify(const std::size_t handle) {
        return drive_change_callbacks.remove(handle);
    }

    void io_system::invoke_drive_change_callbacks(drive_number drv, drive_action act) {
        for (auto &callback : drive_change_callbacks) {
            access_lock.unlock();
            callback.first(callback.second, drv, act);
            access_lock.lock();
        }
    }

    symfile physical_file_proxy(const host_path &path, int mode) {
        return std::make_unique<physical_file>(guest_path{}, path, mode);
    }

    void ro_file_stream::seek(const std::int64_t amount, common::seek_where wh) {
        f_->seek(amount, static_cast<file_seek_mode>(wh));
    }

    bool ro_file_stream::valid() {
        return f_->tell() < f_->size();
    }

    std::uint64_t ro_file_stream::left() {
        if (f_->tell() >= f_->size()) {
            return 0;
        }

        return f_->size() - f_->tell();
    }

    std::uint64_t ro_file_stream::tell() {
        return f_->tell();
    }

    std::uint64_t ro_file_stream::size() {
        return f_->size();
    }

    std::uint64_t ro_file_stream::read(void *buf, const std::uint64_t read_size) {
        std::size_t result = f_->read_file(buf, static_cast<std::uint32_t>(read_size), 1);
        if (result == static_cast<std::size_t>(-1)) {
            return 0;
        }

        return result;
    }

    void wo_file_stream::seek(const std::int64_t amount, common::seek_where wh) {
        f_->seek(amount, static_cast<file_seek_mode>(wh));
    }

    bool wo_file_stream::valid() {
        return f_->valid();
    }

    std::uint64_t wo_file_stream::left() {
        return f_->size() - f_->tell();
    }

    std::uint64_t wo_file_stream::tell() {
        return f_->tell();
    }

    std::uint64_t wo_file_stream::size() {
        return f_->size();
    }

    std::uint64_t wo_file_stream::write(const void *buf, const std::uint64_t write_size) {
        return f_->write_file(buf, static_cast<std::uint32_t>(write_size), 1);
    }
}
