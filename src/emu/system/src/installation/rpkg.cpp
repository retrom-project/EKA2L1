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
#include <system/devices.h>
#include <system/installation/rpkg.h>
#include <system/software.h>

#include <loader/rom.h>

#include <vfs/rpkg_archive.h>
#include <vfs/vfs.h>

#include <common/algorithm.h>
#include <common/buffer.h>
#include <common/cvt.h>
#include <common/fileutils.h>
#include <common/log.h>
#include <common/path.h>
#include <common/platform.h>
#include <common/pystr.h>
#include <common/virtualmem.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <unordered_set>
#include <vector>

#if !EKA2L1_PLATFORM(WIN32)
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace eka2l1::loader {
    static bool write_path_pointer_file(const host_path &pointer_path, const host_path &target_path) {
        common::create_directories(pointer_path.parent());
        common::wo_std_file_stream wf(pointer_path, true);
        if (!wf.valid()) {
            return false;
        }
        const std::string &utf8 = target_path.utf8();
        return wf.write(utf8.data(), utf8.size()) == utf8.size();
    }

    // Place an archive or ROM in-place without falling back to a cross-backend full copy.
    // Read-only files (such as WasmFS ContentFile mounts) and cross-device paths record a
    // tiny `.path` pointer file instead of copying megabytes into MemoryBackend.
    static bool place_in_place_or_pointer(const host_path &src, const host_path &dest, const host_path &pointer_dest) {
        common::create_directories(dest.parent());
#if !EKA2L1_PLATFORM(WIN32)
        struct stat st{};
        if (::stat(src.utf8().c_str(), &st) != 0) {
            return false;
        }
        const bool is_read_only = (st.st_mode & 0222) == 0;
        if (!is_read_only && ::rename(src.utf8().c_str(), dest.utf8().c_str()) == 0) {
            ::unlink(pointer_dest.utf8().c_str());
            common::invalidate_folded_directory_indexes();
            return true;
        }
        return write_path_pointer_file(pointer_dest, src);
#else
        if (common::move_file(src, dest)) {
            common::remove(pointer_dest);
            return true;
        }
        return write_path_pointer_file(pointer_dest, src);
#endif
    }

    static bool should_extract_rpkg_metadata_rel(const std::string &rel_lower) {
        if (rel_lower.rfind("resource/versions/", 0) == 0 || rel_lower.rfind("system/versions/", 0) == 0) {
            return true;
        }
        if (rel_lower == "resource/bootdata/languages.txt" || rel_lower == "system/bootdata/languages.txt"
            || rel_lower == "resource/apps/productinfo.ini" || rel_lower == "sys/bin/hal.dll"
            || rel_lower == "system/libs/hal.dll") {
            return true;
        }
        if (rel_lower.rfind("system/install/series", 0) == 0 || rel_lower.rfind("system/install/uiq", 0) == 0
            || rel_lower.rfind("system/install/dev", 0) == 0 || rel_lower.rfind("system/install/sonyericsson", 0) == 0) {
            return true;
        }
        return false;
    }

    bool should_install_requires_additional_rpkg(const host_path &path) {
        std::optional<rom> rom_parse;
        if (is_seekable_rom_file(path)) {
            auto pager = paged_rom::open(path);
            if (!pager) {
                return false;
            }
            if (pager->rom_base() != 0 && pager->rom_base() != loader::EKA1_ROM_BASE) {
                return true;
            }
            rom_parse = load_rom_from_pager(pager.get());
        } else if (is_gzip_file(path)) {
            void *buf = nullptr;
            std::size_t sz = 0;
            std::size_t cap = 0;
            if (!load_rom_file_to_memory(path, buf, sz, cap)) {
                return false;
            }
            common::ro_buf_stream mem_stream(static_cast<std::uint8_t *>(buf), sz);
            rom_parse = load_rom(reinterpret_cast<common::ro_stream *>(&mem_stream));
            common::unmap_memory(buf, cap);
        } else {
            common::ro_std_file_stream rom_file_stream(path, true);
            if (!rom_file_stream.valid()) {
                return false;
            }
            rom_parse = load_rom(reinterpret_cast<common::ro_stream *>(&rom_file_stream));
        }

        if (!rom_parse.has_value()) {
            return false;
        }

        if (rom_parse->header.rom_base != loader::EKA1_ROM_BASE) {
            return true;
        }

        // A core-only EKA1 dump leaves the device naming files in ROFS.
        for (const std::string &naming_file : device_naming_files()) {
            if (rom_parse->burn_tree_find_entry(guest_path::from_utf8("z:\\" + naming_file)).has_value()) {
                return false;
            }
        }

        return true;
    }

    static bool should_extract_rpkg_metadata_entry(const std::u16string &raw_path) {
        if (raw_path.size() <= 3) {
            return false;
        }
        std::string rel = common::ucs2_to_utf8(raw_path.substr(3));
        for (char &c : rel) {
            if (c == '\\') {
                c = '/';
            } else if (c >= 'A' && c <= 'Z') {
                c = static_cast<char>(c - 'A' + 'a');
            }
        }
        return should_extract_rpkg_metadata_rel(rel);
    }

    static bool skip_rpkg_payload(FILE *f, const std::uint64_t data_size) {
        if (data_size == 0) {
            return true;
        }
#if EKA2L1_PLATFORM(WIN32)
        return _fseeki64(f, static_cast<__int64>(data_size), SEEK_CUR) == 0;
#else
        return fseeko(f, static_cast<off_t>(data_size), SEEK_CUR) == 0;
#endif
    }

    static bool extract_file(const host_path &devices_rom_path, FILE *parent, rpkg_entry &ent, const std::size_t total,
        std::unordered_set<host_path> &created_directories, progress_changed_callback progress_cb,
        cancel_requested_callback cancel_cb) {
        const std::string file_full_relative = common::ucs2_to_utf8(ent.path.substr(3));
        const host_path real_path = eka2l1::host_path{add_path(devices_rom_path, "/temp/")}.resolve_guest(eka2l1::guest_path::from_utf8(file_full_relative));

        host_path dir = real_path.parent();
        const bool directory_is_cached = created_directories.find(dir) != created_directories.end();
        if (!directory_is_cached) {
            common::create_directories(dir);
        }

        common::wo_std_file_stream wf(real_path, true);

        if (!wf.valid()) {
            LOG_INFO(SYSTEM, "Skipping with real path: {}, dir: {}", real_path, dir);
            return false;
        }

        if (!directory_is_cached) {
            // Opening the output proves the directory exists. Cache only after
            // that succeeds so a transient creation failure can still be retried.
            created_directories.emplace(dir);
        }

        int64_t left = ent.data_size;
        int64_t take_def = 0x10000;

        std::array<char, 0x10000> temp;
        bool failed = false;

        while (left) {
            if (progress_cb) {
                progress_cb(ftell(parent), total);
            }

            if (cancel_cb && cancel_cb()) {
                failed = true;
                break;
            }

            int64_t take = left < take_def ? left : take_def;

            if (fread(temp.data(), 1, take, parent) != take) {
                failed = true;
                break;
            }

            if (wf.write(temp.data(), take) != take) {
                failed = true;
                break;
            }

            left -= take;
        }

        return !failed;
    }

    device_installation_error install_rom(device_manager *dvcmngr, const host_path &path, const host_path &rom_resident_path, const host_path &drives_z_resident_path, const bool isolate_drives, progress_changed_callback progress_cb, cancel_requested_callback cancel_cb, const bool mount_in_place) {
        const host_path temp_z_path(eka2l1::add_path(drives_z_resident_path, "temp\\"));
        progress_changed_callback wrapped_cb_1 = nullptr;

        if (progress_cb) {
            wrapped_cb_1 = [progress_cb](const std::size_t taked, const std::size_t total) {
                progress_cb(taked / 3, total);
            };
        }

        bool err = false;
        if (is_seekable_rom_file(path)) {
            auto pager = paged_rom::open(path);
            if (pager) {
                paged_rom_stream rom_stream(pager.get());
                err = loader::dump_rom_files(reinterpret_cast<common::ro_stream *>(&rom_stream), temp_z_path, wrapped_cb_1, cancel_cb);
            }
        } else if (is_gzip_file(path)) {
            void *rom_buf = nullptr;
            std::size_t rom_sz = 0;
            std::size_t rom_cap = 0;
            if (load_rom_file_to_memory(path, rom_buf, rom_sz, rom_cap)) {
                common::ro_buf_stream mem_stream(static_cast<std::uint8_t *>(rom_buf), rom_sz);
                err = loader::dump_rom_files(reinterpret_cast<common::ro_stream *>(&mem_stream), temp_z_path, wrapped_cb_1, cancel_cb);
                common::unmap_memory(rom_buf, rom_cap);
            }
        } else {
            common::ro_std_file_stream rom_file_stream(path, true);
            err = loader::dump_rom_files(reinterpret_cast<common::ro_stream *>(&rom_file_stream), temp_z_path, wrapped_cb_1, cancel_cb);
        }

        if (!err) {
            common::delete_folder(temp_z_path);
            return device_installation_rom_file_corrupt;
        }

        if (progress_cb) {
            progress_cb(1, 3);
        }

        epocver ver = determine_rpkg_symbian_version(temp_z_path);

        std::string manufacturer;
        std::string firmcode;
        std::string model;

        if (!determine_rpkg_product_info(temp_z_path, manufacturer, firmcode, model)) {
            LOG_ERROR(SYSTEM, "Revert all changes");
            eka2l1::common::delete_folder(temp_z_path);

            return device_installation_determine_product_failure;
        }

        if (dvcmngr->get(firmcode)) {
            LOG_ERROR(SYSTEM, "The device already exists, revert all changes");
            eka2l1::common::delete_folder(temp_z_path);

            return device_installation_already_exist;
        }

        // Only an RPKG carries the machine UID in its header; a bare ROM has to be
        // asked for it, or every guest that branches on the model sees a zero.
        const std::uint32_t machine_uid = determine_rpkg_machine_uid(temp_z_path);

        auto firmcode_low = common::lowercase_string(firmcode);

        // Rename temp folder to its product code
        eka2l1::common::move_file(temp_z_path, eka2l1::host_path{add_path(drives_z_resident_path, firmcode_low + "\\")});
        const add_device_error err_adddvc = dvcmngr->add_new_device(firmcode, model, manufacturer, ver,
            machine_uid, isolate_drives);

        if (err_adddvc != add_device_none) {
            LOG_ERROR(SYSTEM, "This device ({}) failed to be install, revert all changes", firmcode);
            common::delete_folder(eka2l1::host_path{add_path(drives_z_resident_path, firmcode_low + "\\")});

            return device_installation_general_failure;
        }

        if (progress_cb) {
            progress_cb(2, 3);
        }

        const host_path rom_path(add_path(rom_resident_path, firmcode_low + "\\"));
        common::create_directories(rom_path);

        const host_path rom_dest{ eka2l1::add_path(rom_path, "SYM.ROM") };
        const host_path rom_pointer{ rom_dest.utf8() + ".path" };
        const bool placed = mount_in_place
            ? place_in_place_or_pointer(path, rom_dest, rom_pointer)
            : eka2l1::common::copy_file(path, rom_dest, true);
        if (!placed) {
            dvcmngr->delete_device(firmcode);
            common::delete_folder(eka2l1::host_path{add_path(drives_z_resident_path, firmcode_low + "\\")});
            return device_installation_rom_fail_to_copy;
        }

        if (progress_cb) {
            progress_cb(3, 3);
        }

        return device_installation_none;
    }

    device_installation_error install_rom_with_optional_rpkg(device_manager *dvcmngr, const host_path &rom_path,
        const host_path &rpkg_path, const host_path &rom_resident_path, const host_path &drives_z_resident_path,
        const bool isolate_drives, progress_changed_callback progress_cb, cancel_requested_callback cancel_cb,
        const bool mount_rpkg_in_place) {
        if (!common::exists(rom_path)) {
            return device_installation_not_exist;
        }

        if (rpkg_path.empty() && !should_install_requires_additional_rpkg(rom_path)) {
            return install_rom(dvcmngr, rom_path, rom_resident_path, drives_z_resident_path, isolate_drives, progress_cb, cancel_cb, mount_rpkg_in_place);
        }

        if (rpkg_path.empty() || !common::exists(rpkg_path)) {
            return device_installation_rpkg_missing;
        }

        // The resident ROM copy below is on this path only, and it is a sizeable share of the wait -
        // leave it the last tenth of the bar.
        progress_changed_callback wrapped_cb = nullptr;

        if (progress_cb) {
            wrapped_cb = [progress_cb](const std::size_t done, const std::size_t total) {
                progress_cb(done * 9 / 10, total);
            };
        }

        std::string firmware_code;
        const device_installation_error result = install_rpkg(dvcmngr, rpkg_path, drives_z_resident_path,
            firmware_code, isolate_drives, wrapped_cb, cancel_cb, mount_rpkg_in_place);

        if (result != device_installation_none) {
            return result;
        }

        // Past the point of no return: the device is in devices.yml and its drive Z is populated, so a
        // cancel arriving now is ignored rather than left half-installed.
        const host_path rom_directory(add_path(rom_resident_path, common::lowercase_string(firmware_code) + "\\"));
        common::create_directories(rom_directory);

        const host_path rom_dest{ add_path(rom_directory, "SYM.ROM") };
        const host_path rom_pointer{ rom_dest.utf8() + ".path" };
        const bool placed = mount_rpkg_in_place
            ? place_in_place_or_pointer(rom_path, rom_dest, rom_pointer)
            : common::copy_file(rom_path, rom_dest, true);
        if (!placed) {
            return device_installation_rom_fail_to_copy;
        }

        if (progress_cb) {
            progress_cb(10, 10);
        }

        return device_installation_none;
    }

    device_installation_error install_rpkg(device_manager *dvcmngr, const host_path &path, const host_path &devices_rom_path,
        std::string &firmware_code_ret, const bool isolate_drives, progress_changed_callback progress_cb, cancel_requested_callback cancel_cb,
        const bool mount_in_place) {
        if (!common::exists(path)) {
            return device_installation_not_exist;
        }

        const host_path folder_extracted(add_path(devices_rom_path, "temp\\"));
        std::uint32_t machine_uid = 0;

        if (rpkg_archive::is_pkzip_file(path)) {
            auto archive = rpkg_archive::open(path);
            if (!archive) {
                return device_installation_rpkg_corrupt;
            }
            const auto &keys = archive->file_keys();
            const std::size_t total = std::max<std::size_t>(1, keys.size() * 10 / 9);
            std::size_t done = 0;
            bool extraction_failed = false;

            common::create_directories(folder_extracted);

            for (const std::string &key : keys) {
                if (cancel_cb && cancel_cb()) {
                    extraction_failed = true;
                    break;
                }
                const auto *rec = archive->find_file(key);
                if (!rec) {
                    continue;
                }
                if (!mount_in_place || should_extract_rpkg_metadata_rel(rec->rel_lower)) {
                    const host_path dest = folder_extracted.resolve_guest(guest_path::from_utf8(rec->rel_orig));
                    if (!archive->extract_to_file(*rec, dest)) {
                        extraction_failed = true;
                        break;
                    }
                }
                ++done;
                if (progress_cb) {
                    progress_cb(done, total);
                }
            }

            if (cancel_cb && cancel_cb()) {
                common::delete_folder(folder_extracted);
                return device_installation_general_failure;
            }
            if (extraction_failed) {
                common::delete_folder(folder_extracted);
                return device_installation_rpkg_corrupt;
            }
            machine_uid = determine_rpkg_machine_uid(folder_extracted);
        } else {
            FILE *f = common::open_c_file(path, "rb");

            if (!f) {
                return device_installation_not_exist;
            }

            fseek(f, 0, SEEK_END);

            // Total steps is 10. For progress reporting.
            const std::size_t total_size = ftell(f) * 10 / 9;

            fseek(f, 0, SEEK_SET);

            rpkg_header header;

            std::size_t total_read_size = 0;

            if (fread(&header.magic, 4, 4, f) != 4) {
                fclose(f);
                return device_installation_insufficent;
            }

            total_read_size = 16;
            std::uint8_t is_ver_one = 1;

            if ((header.magic[0] == 'R') && (header.magic[1] == 'P') && (header.magic[2] == 'K')) {
                switch (header.magic[3]) {
                case 'G':
                    is_ver_one = 1;
                    break;

                case '2':
                    is_ver_one = 0;
                    break;

                default:
                    fclose(f);
                    return device_installation_rpkg_corrupt;
                }
            } else {
                fclose(f);
                return device_installation_rpkg_corrupt;
            }

            total_read_size += fread(&header.major_rom, 1, 1, f);
            total_read_size += fread(&header.minor_rom, 1, 1, f);
            total_read_size += fread(&header.build_rom, 1, 2, f);
            total_read_size += fread(&header.count, 1, 4, f);

            header.machine_uid = 0;
            header.header_size = 0;

            if (!is_ver_one) {
                total_read_size += fread(&header.header_size, 1, 4, f);
                total_read_size += fread(&header.machine_uid, 1, 4, f);
            } else {
                header.header_size = 24;
            }

            if (total_read_size != header.header_size) {
                fclose(f);
                return device_installation_rpkg_corrupt;
            }

            // An RPKG usually contains many files in the same directory. Keep this
            // cache local to one extraction so repeated entries do not stat the same
            // directory hierarchy again, without retaining stale filesystem state.
            std::unordered_set<host_path> created_directories;
            std::uint32_t extracted_entries = 0;
            bool extraction_failed = false;

            while (!feof(f)) {
                total_read_size = 0;

                rpkg_entry entry;

                total_read_size += fread(&entry.attrib, 1, 8, f);
                total_read_size += fread(&entry.time, 1, 8, f);
                total_read_size += fread(&entry.path_len, 1, 8, f);

                if (total_read_size != 24) {
                    extraction_failed = total_read_size != 0 || ferror(f);
                    break;
                }

                entry.path.resize(entry.path_len);

                total_read_size = 0;

                total_read_size += fread(entry.path.data(), 1, entry.path_len * 2, f);
                total_read_size += fread(&entry.data_size, 1, 8, f);

                if (total_read_size != entry.path_len * 2 + 8) {
                    extraction_failed = true;
                    break;
                }

                if (mount_in_place && !should_extract_rpkg_metadata_entry(entry.path)) {
                    if (!skip_rpkg_payload(f, entry.data_size)) {
                        extraction_failed = true;
                        break;
                    }
                } else {
                    LOG_INFO(SYSTEM, "Extracting: {}", common::ucs2_to_utf8(entry.path));

                    if (!extract_file(devices_rom_path, f, entry, total_size, created_directories, progress_cb, cancel_cb)) {
                        extraction_failed = true;
                        break;
                    }
                }
                ++extracted_entries;

                if (progress_cb) {
                    progress_cb(ftell(f), total_size);
                }
            }

            fclose(f);

            if (cancel_cb && cancel_cb()) {
                common::delete_folder(folder_extracted);
                return device_installation_general_failure;
            }

            // Legacy RPKG dumps may leave the entry count uninitialized.
            if (extraction_failed || (!is_ver_one && extracted_entries != header.count)) {
                common::delete_folder(folder_extracted);
                return device_installation_rpkg_corrupt;
            }
            machine_uid = header.machine_uid;
        }

        if (progress_cb) {
            progress_cb(9, 10);
        }

        epocver ver = determine_rpkg_symbian_version(folder_extracted);

        std::string manufacturer;
        std::string firmcode;
        std::string model;

        if (!determine_rpkg_product_info(folder_extracted, manufacturer, firmcode, model)) {
            LOG_ERROR(SYSTEM, "Revert all changes");
            common::delete_folder(folder_extracted);

            return device_installation_determine_product_failure;
        }

        if (dvcmngr->get(firmcode)) {
            LOG_ERROR(SYSTEM, "The device already exists, revert all changes");
            common::delete_folder(folder_extracted);

            return device_installation_already_exist;
        }

        auto firmcode_low = common::lowercase_string(firmcode);
        firmware_code_ret = firmcode_low;

        // Rename temp folder to its product code
        eka2l1::common::move_file(folder_extracted, eka2l1::host_path{add_path(devices_rom_path, firmcode_low + "\\")});
        const add_device_error err_adddvc = dvcmngr->add_new_device(firmcode, model, manufacturer, ver, machine_uid, isolate_drives);

        if (err_adddvc != add_device_none) {
            LOG_ERROR(SYSTEM, "This device ({}) failed to be install, revert all changes", firmcode);
            common::delete_folder(eka2l1::host_path{add_path(devices_rom_path, firmcode_low + "\\")});

            return device_installation_general_failure;
        }

        if (mount_in_place) {
            const host_path rpkg_dest{ add_path(devices_rom_path, firmcode_low + ".rpkg") };
            const host_path rpkg_pointer{ add_path(devices_rom_path, firmcode_low + ".rpkg.path") };
            if (!place_in_place_or_pointer(path, rpkg_dest, rpkg_pointer)) {
                LOG_ERROR(SYSTEM, "Failed to place in-place ROFS archive at {}", rpkg_dest);
                dvcmngr->delete_device(firmcode);
                common::delete_folder(eka2l1::host_path{add_path(devices_rom_path, firmcode_low + "\\")});
                return device_installation_general_failure;
            }
        }

        if (progress_cb) {
            progress_cb(10, 10);
        }

        return device_installation_none;
    }
}
