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
            , input_path(inpp) {
            file_ptr = ptr<std::uint8_t>(file.address_lin).get(mem);
            crr_pos = 0;
        }

        uint64_t size() const override {
            return file.size;
        }

        bool valid() override {
            return crr_pos < file.size;
        }

        size_t read_file(void *data, uint32_t size, uint32_t count) override {
            if (!file_ptr || crr_pos >= file.size) {
                return 0;
            }
            auto will_read = std::min((uint64_t)count * size, file.size - crr_pos);
            memcpy(data, &file_ptr[crr_pos], will_read);

            crr_pos += will_read;

            return static_cast<int>(will_read);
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
    }

    struct rpkg_entry_record {
        std::uint64_t data_offset = 0;
        std::uint64_t data_size = 0;
        std::uint64_t attrib = 0;
        std::uint64_t time = 0;
        std::string name;      // Original filename spelling (UTF-8)
        std::string rel_orig;  // Original relative path with '/' separator (UTF-8)
        std::string rel_lower; // Lowercase relative path with '/' separator (UTF-8)
        bool is_dir = false;
    };

    class rpkg_archive {
#if EKA2L1_PLATFORM(WIN32)
        FILE *file_ = nullptr;
        mutable std::mutex io_mutex_;
#else
        int fd_ = -1;
#endif
        std::unordered_map<std::string, rpkg_entry_record> entries_;
        std::unordered_map<std::string, std::vector<rpkg_entry_record>> dirs_;

    public:
        rpkg_archive() = default;
        ~rpkg_archive() {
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

        static std::shared_ptr<rpkg_archive> open(const host_path &rpkg_path) {
            FILE *scan = common::open_c_file(rpkg_path, "rb");
            if (!scan) {
                return nullptr;
            }

            std::uint32_t magic[4]{};
            if (fread(magic, 4, 4, scan) != 4) {
                fclose(scan);
                return nullptr;
            }
            if (magic[0] != 'R' || magic[1] != 'P' || magic[2] != 'K'
                || (magic[3] != 'G' && magic[3] != '2')) {
                fclose(scan);
                return nullptr;
            }
            const bool is_ver_one = (magic[3] == 'G');

            std::uint8_t header_tail[16]{};
            const std::size_t tail_need = is_ver_one ? 8 : 16;
            if (fread(header_tail, 1, tail_need, scan) != tail_need) {
                fclose(scan);
                return nullptr;
            }

            auto archive = std::make_shared<rpkg_archive>();
            // Root directory always exists.
            rpkg_entry_record root_rec;
            root_rec.is_dir = true;
            archive->entries_.emplace("", root_rec);
            archive->dirs_.emplace("", std::vector<rpkg_entry_record>{});

            std::unordered_map<std::string, std::unordered_map<std::string, std::size_t>> dir_child_idx;
            std::vector<char16_t> path_buf;

            while (!feof(scan)) {
                std::uint64_t hdr3[3]{};
                const std::size_t r = fread(hdr3, 1, 24, scan);
                if (r != 24) {
                    break;
                }
                const std::uint64_t attrib = hdr3[0];
                const std::uint64_t mtime = hdr3[1];
                const std::uint64_t path_len = hdr3[2];
                if (path_len > 4096) {
                    break;
                }
                path_buf.resize(static_cast<std::size_t>(path_len));
                if (path_len > 0 && fread(path_buf.data(), 2, static_cast<std::size_t>(path_len), scan) != path_len) {
                    break;
                }
                std::uint64_t data_size = 0;
                if (fread(&data_size, 1, 8, scan) != 8) {
                    break;
                }

#if EKA2L1_PLATFORM(WIN32)
                const std::uint64_t data_offset = static_cast<std::uint64_t>(_ftelli64(scan));
                if (_fseeki64(scan, static_cast<__int64>(data_size), SEEK_CUR) != 0) {
                    break;
                }
#else
                const off_t off_now = ftello(scan);
                if (off_now < 0) {
                    break;
                }
                const std::uint64_t data_offset = static_cast<std::uint64_t>(off_now);
                if (fseeko(scan, static_cast<off_t>(data_size), SEEK_CUR) != 0) {
                    break;
                }
#endif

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

                // Register every intermediate directory prefix, preserving exact spelling.
                std::string cur_orig;
                std::string cur_lower;
                std::size_t pos = 0;
                while (true) {
                    const std::size_t slash = rel_orig.find('/', pos);
                    const bool is_leaf = (slash == std::string::npos);
                    const std::string comp = is_leaf
                        ? rel_orig.substr(pos)
                        : rel_orig.substr(pos, slash - pos);
                    if (comp.empty()) {
                        if (is_leaf) break;
                        pos = slash + 1;
                        continue;
                    }
                    const std::string parent_lower = cur_lower;
                    if (!cur_orig.empty()) {
                        cur_orig.push_back('/');
                        cur_lower.push_back('/');
                    }
                    cur_orig += comp;
                    cur_lower += ascii_lower_str(comp);

                    if (!is_leaf) {
                        if (archive->entries_.find(cur_lower) == archive->entries_.end()) {
                            rpkg_entry_record drec;
                            drec.name = comp;
                            drec.rel_orig = cur_orig;
                            drec.rel_lower = cur_lower;
                            drec.is_dir = true;
                            archive->entries_.emplace(cur_lower, drec);
                            archive->dirs_.emplace(cur_lower, std::vector<rpkg_entry_record>{});

                            auto &idx_map = dir_child_idx[parent_lower];
                            const std::string comp_lower = ascii_lower_str(comp);
                            if (idx_map.find(comp_lower) == idx_map.end()) {
                                auto &vec = archive->dirs_[parent_lower];
                                idx_map.emplace(comp_lower, vec.size());
                                vec.push_back(std::move(drec));
                            }
                        }
                        pos = slash + 1;
                    } else {
                        rpkg_entry_record frec;
                        frec.data_offset = data_offset;
                        frec.data_size = data_size;
                        frec.attrib = attrib;
                        frec.time = mtime;
                        frec.name = comp;
                        frec.rel_orig = cur_orig;
                        frec.rel_lower = cur_lower;
                        frec.is_dir = false;
                        archive->entries_[cur_lower] = frec;

                        auto &idx_map = dir_child_idx[parent_lower];
                        const std::string comp_lower = ascii_lower_str(comp);
                        auto &vec = archive->dirs_[parent_lower];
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

            fclose(scan);

#if EKA2L1_PLATFORM(WIN32)
            archive->file_ = common::open_c_file(rpkg_path, "rb");
            if (!archive->file_) {
                return nullptr;
            }
#else
            archive->fd_ = ::open(rpkg_path.utf8().c_str(), O_RDONLY);
            if (archive->fd_ < 0) {
                return nullptr;
            }
#endif
            return archive;
        }

        const rpkg_entry_record *find_entry(const std::string &rel_lower) const {
            const auto it = entries_.find(rel_lower);
            return (it != entries_.end()) ? &it->second : nullptr;
        }

        const rpkg_entry_record *find_file(const std::string &rel_lower) const {
            const auto *rec = find_entry(rel_lower);
            return (rec && !rec->is_dir) ? rec : nullptr;
        }

        const std::vector<rpkg_entry_record> *list_dir(const std::string &dir_lower) const {
            const auto it = dirs_.find(dir_lower);
            return (it != dirs_.end()) ? &it->second : nullptr;
        }

        std::size_t read_at(const std::uint64_t offset, void *buf, const std::size_t len) const {
            if (len == 0) {
                return 0;
            }
#if EKA2L1_PLATFORM(WIN32)
            std::lock_guard<std::mutex> lock(io_mutex_);
            if (!file_) {
                return 0;
            }
            if (_fseeki64(file_, static_cast<__int64>(offset), SEEK_SET) != 0) {
                return 0;
            }
            return fread(buf, 1, len, file_);
#else
            if (fd_ < 0) {
                return 0;
            }
            std::size_t done = 0;
            auto *dst = static_cast<std::uint8_t *>(buf);
            while (done < len) {
                const ssize_t n = ::pread(fd_, dst + done, len - done, static_cast<off_t>(offset + done));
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

        bool extract_to_file(const rpkg_entry_record &rec, const host_path &dest) const {
            if (rec.is_dir) {
                common::create_directories(dest);
                return true;
            }
            common::create_directories(dest.parent());
            common::wo_std_file_stream wf(dest, true);
            if (!wf.valid()) {
                return false;
            }
            std::array<char, 0x10000> buf;
            std::uint64_t left = rec.data_size;
            std::uint64_t off = rec.data_offset;
            while (left > 0) {
                const std::size_t take = static_cast<std::size_t>(std::min<std::uint64_t>(left, buf.size()));
                if (read_at(off, buf.data(), take) != take) {
                    return false;
                }
                if (wf.write(buf.data(), take) != take) {
                    return false;
                }
                off += take;
                left -= take;
            }
            return true;
        }
    };

    struct rpkg_file : public file {
        std::shared_ptr<rpkg_archive> archive_;
        rpkg_entry_record rec_;
        guest_path input_name_;
        std::uint64_t pos_ = 0;
        bool closed_ = false;

        rpkg_file(std::shared_ptr<rpkg_archive> archive, rpkg_entry_record rec, const guest_path &inpp)
            : archive_(std::move(archive))
            , rec_(std::move(rec))
            , input_name_(inpp) {
        }

        std::uint64_t size() const override {
            return rec_.data_size;
        }

        bool valid() override {
            return !closed_ && archive_ && pos_ < rec_.data_size;
        }

        int file_mode() const override {
            return READ_MODE | BIN_MODE;
        }

        std::size_t read_file(void *data, std::uint32_t size, std::uint32_t count) override {
            if (closed_ || !archive_ || pos_ >= rec_.data_size || size == 0 || count == 0) {
                return 0;
            }
            const std::uint64_t want = std::min<std::uint64_t>(static_cast<std::uint64_t>(size) * count, rec_.data_size - pos_);
            const std::size_t got = archive_->read_at(rec_.data_offset + pos_, data, static_cast<std::size_t>(want));
            pos_ += got;
            return got;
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
        std::size_t index_ = 0;
        std::optional<entry_info> peek_info_;
        bool peeking_ = false;

    public:
        rpkg_directory(abstract_file_system *inst, std::shared_ptr<rpkg_archive> archive,
            guest_path vir_path, std::vector<rpkg_entry_record> entries, std::string filter,
            epoc::uid_type type, const std::uint32_t attrib)
            : directory(attrib)
            , inst_(inst)
            , archive_(std::move(archive))
            , vir_path_(std::move(vir_path))
            , entries_(std::move(entries))
            , filter_(std::move(filter))
            , utype_(type) {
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
                    std::array<std::uint32_t, 4> checked_uid{};
                    bool read_ok = false;
                    if (rec.data_size >= sizeof(checked_uid) && rec.data_offset > 0 && archive_) {
                        read_ok = archive_->read_at(rec.data_offset, checked_uid.data(), sizeof(checked_uid)) == sizeof(checked_uid);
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
            base /= host_path(common::lowercase_string(firmcode));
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
                const host_path rpkg_file_path{ add_path(physical_path, common::lowercase_string(firmcode) + ".rpkg") };
                if (common::exists(rpkg_file_path)) {
                    rpkg_ = rpkg_archive::open(rpkg_file_path);
                    if (rpkg_) {
                        LOG_INFO(VFS, "Mounted in-place RPKG archive {} for drive Z:", rpkg_file_path);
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
            if (!rpkg_) {
                return physical_file_system::exists(path);
            }
            std::string rel_lower, rel_orig;
            if (!normalize_rom_rel_path(path, rel_lower, rel_orig)) {
                return false;
            }
            if (rpkg_->find_entry(rel_lower) != nullptr) {
                return true;
            }
            return physical_file_system::exists(path);
        }

        std::optional<host_path> get_raw_path(const guest_path &path) override {
            if (!rpkg_) {
                return physical_file_system::get_raw_path(path);
            }
            std::string rel_lower, rel_orig;
            if (!normalize_rom_rel_path(path, rel_lower, rel_orig)) {
                return std::nullopt;
            }
            const auto *rec = rpkg_->find_entry(rel_lower);
            const host_path phys = build_physical_rom_path(rec ? rec->rel_orig : rel_orig);
            {
                std::lock_guard<std::mutex> lock(rpkg_mat_mutex_);
                raw_path_touched_.insert(rel_lower);
                if (!common::exists(phys)) {
                    if (rec) {
                        rpkg_->extract_to_file(*rec, phys);
                    } else if (!rel_orig.empty()) {
                        common::create_directories(phys.parent());
                    }
                }
            }
            return phys;
        }

        abstract_file_system_err_code is_entry_in_rom(const guest_path &path) override {
            // Don't bother getting an entry if it's not even available on host
            if (!exists(path)) {
                return abstract_file_system_err_code::no;
            }

            if (rom_cache->burn_tree_find_entry(path)) {
                return abstract_file_system_err_code::ok;
            }

            return abstract_file_system_err_code::no;
        }

        std::unique_ptr<file> open_file(const guest_path &path, const int mode) override {
            if (mode & WRITE_MODE) {
                LOG_ERROR(VFS, "Opening a read-only file (ROM + ROFS) with write mode");
                return nullptr;
            }

            // Don't bother getting an entry if it's not even available on host
            if (!exists(path)) {
                return nullptr;
            }

            guest_path new_path = path;

            if (static_cast<int>(ver) >= static_cast<int>(epocver::eka2)) {
                if (new_path.substr(2, 12) == u"\\system\\libs") {
                    new_path.replace(2, 12, u"\\sys\\bin");
                } else if (new_path.substr(2, 16) == u"\\system\\programs") {
                    new_path.replace(2, 16, u"\\sys\\bin");
                }
            }

            auto entry = rom_cache->burn_tree_find_entry(new_path);

            if (rpkg_) {
                std::string rel_lower, rel_orig;
                if (!normalize_rom_rel_path(new_path, rel_lower, rel_orig)) {
                    return nullptr;
                }
                if (is_raw_touched(rel_lower)) {
                    auto ff = physical_file_system::open_file(new_path, mode);
                    if (!entry || (ff && (mode & PREFER_PHYSICAL) && (ff->size() != entry->size))) {
                        return ff;
                    }
                    return std::make_unique<rom_file>(mem, rom_cache, *entry, path);
                }
                const auto *rec = rpkg_->find_file(rel_lower);
                if (rec) {
                    if (!entry || ((mode & PREFER_PHYSICAL) && (rec->data_size != entry->size))) {
                        return std::make_unique<rpkg_file>(rpkg_, *rec, path);
                    }
                    return std::make_unique<rom_file>(mem, rom_cache, *entry, path);
                }
                auto ff = physical_file_system::open_file(new_path, mode);
                if (!entry || (ff && (mode & PREFER_PHYSICAL) && (ff->size() != entry->size))) {
                    return ff;
                }
                return std::make_unique<rom_file>(mem, rom_cache, *entry, path);
            }

            auto ff = physical_file_system::open_file(new_path, mode);

            // Dont change order!
            if (!entry || (ff && (mode & PREFER_PHYSICAL) && (ff->size() != entry->size))) {
                return ff;
            }

            return std::make_unique<rom_file>(mem, rom_cache, *entry, path);
        }

        std::unique_ptr<directory> open_directory(const guest_path &path, epoc::uid_type type, const std::uint32_t attrib) override {
            if (!rpkg_) {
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

            const auto *rpkg_children = rpkg_->list_dir(dir_lower);
            const host_path phys_dir = build_physical_rom_path(dir_orig);
            const bool phys_exists = common::exists(phys_dir) && common::is_dir(phys_dir);
            if (!rpkg_children && !phys_exists) {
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
                            merged.push_back(std::move(extra));
                        }
                    }
                }
            }

            return std::make_unique<rpkg_directory>(this, rpkg_, vir_path, std::move(merged), filter, type, attrib);
        }

        std::optional<entry_info> get_entry_info(const guest_path &path) override {
            // Don't bother getting an entry if it's not even available on host
            if (!exists(path)) {
                return std::nullopt;
            }

            auto entry = rom_cache->burn_tree_find_entry(path);

            if (!entry) {
                if (rpkg_) {
                    std::string rel_lower, rel_orig;
                    if (!normalize_rom_rel_path(path, rel_lower, rel_orig)) {
                        return std::nullopt;
                    }
                    if (is_raw_touched(rel_lower)) {
                        if (auto phys_info = physical_file_system::get_entry_info(path)) {
                            return phys_info;
                        }
                    }
                    if (const auto *rec = rpkg_->find_entry(rel_lower)) {
                        entry_info info;
                        info.type = rec->is_dir ? io_component_type::dir : io_component_type::file;
                        info.size = rec->is_dir ? 0 : static_cast<std::size_t>(rec->data_size);
                        info.last_write = rec->time;
                        info.full_path = path;
                        info.name = rec->name.empty() ? path.filename() : guest_path::from_utf8(rec->name);
                        info.attribute = mappings[static_cast<int>(rpkg_drive_)].first.attribute;
                        return info;
                    }
                }
                return physical_file_system::get_entry_info(path);
            }

            entry_info info;
            info.type = (entry->attrib & 0x10) ? io_component_type::dir : io_component_type::file;
            info.has_raw_attribute = true;
            info.raw_attribute = entry->attrib;
            info.size = entry->size;
            info.name = guest_path(entry->name);
            info.full_path = path;
            info.last_write = (rom_cache->header.rom_base == loader::EKA1_ROM_BASE) ? rom_cache->header.eka1_diff0.time
                                                                                    : rom_cache->header.eka2_diff0.time;

            return info;
        }

        std::optional<guest_path> find_entry_with_address(const guest_path &clue, const address addr) override {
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
