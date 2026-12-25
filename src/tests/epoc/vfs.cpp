#include <catch2/catch.hpp>
#include <common/algorithm.h>
#include <common/buffer.h>
#include <common/cvt.h>
#include <common/crypt.h>
#include <common/fileutils.h>
#include <common/path.h>
#include <common/types.h>
#include <common/virtualmem.h>
#include <config/config.h>
#include <loader/rom.h>
#include <mem/mem.h>
#include <services/fs/std.h>
#include <vfs/rpkg_archive.h>
#include <vfs/vfs.h>

#include <zlib.h>

#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <sys/stat.h>

TEST_CASE("uid_directory_listing_preserves_directories_and_untyped_files", "vfs") {
    const std::string root = "vfs_uid_listing";
    eka2l1::common::delete_folder(eka2l1::host_path{root});
    eka2l1::common::create_directories(eka2l1::host_path{eka2l1::add_path(root, "Free Demo Levels")});
    {
        std::ofstream empty(eka2l1::add_path(root, "empty.dat"), std::ios::binary);
        std::ofstream typed(eka2l1::add_path(root, "typed.dat"), std::ios::binary);
        const eka2l1::epoc::uid_type uid{ 1, 2, 3 };
        typed.write(reinterpret_cast<const char *>(&uid), sizeof(uid));
        const auto checksum = eka2l1::crypt::calculate_checked_uid_checksum(reinterpret_cast<const std::uint32_t *>(&uid));
        typed.write(reinterpret_cast<const char *>(&checksum), sizeof(checksum));
        std::ofstream short_file(eka2l1::add_path(root, "short.dat"), std::ios::binary);
        short_file.write(reinterpret_cast<const char *>(&uid), sizeof(uid));
        std::ofstream corrupt(eka2l1::add_path(root, "corrupt.dat"), std::ios::binary);
        corrupt.write(reinterpret_cast<const char *>(&uid), sizeof(uid));
        const std::uint32_t invalid_checksum = checksum ^ 1;
        corrupt.write(reinterpret_cast<const char *>(&invalid_checksum), sizeof(invalid_checksum));
    }

    eka2l1::io_system io;
    auto fs = eka2l1::create_physical_filesystem(epocver::epoc70, "");
    io.add_filesystem(fs);
    REQUIRE(io.mount_physical_path(drive_number::drive_a, drive_media::physical, io_attrib_internal,
        eka2l1::host_path{root}));

    const auto attributes = io_attrib_include_file | io_attrib_include_dir | io_attrib_allow_uid;
    auto dir = io.open_dir(eka2l1::guest_path{u"A:\\"}, {}, attributes);
    REQUIRE(dir);
    std::vector<std::string> names;
    while (auto entry = dir->get_next_entry()) {
        names.push_back(entry->name.utf8());
    }
    std::sort(names.begin(), names.end());
    REQUIRE(names == std::vector<std::string>{ "Free Demo Levels", "corrupt.dat", "empty.dat", "short.dat", "typed.dat" });

    dir = io.open_dir(eka2l1::guest_path{u"A:\\"}, { 1, 2, 3 }, attributes);
    REQUIRE(dir);
    names.clear();
    while (auto entry = dir->get_next_entry()) {
        names.push_back(entry->name.utf8());
    }
    std::sort(names.begin(), names.end());
    REQUIRE(names == std::vector<std::string>{ "Free Demo Levels", "typed.dat" });
    eka2l1::common::delete_folder(eka2l1::host_path{root});
}

struct io_scope_guard {
    eka2l1::io_system *io;

    io_scope_guard(eka2l1::io_system &io_sys)
        : io(&io_sys) {
        auto physical_fs = eka2l1::create_physical_filesystem(epocver::epoc94, "");
        io->add_filesystem(physical_fs);
    }

    ~io_scope_guard() {
    }
};

TEST_CASE("drive_remount_after_notification_removal", "vfs") {
    eka2l1::io_system io;
    io_scope_guard guard(io);
    int removed_calls = 0;
    int active_calls = 0;
    const auto removed = io.register_drive_change_notify([&](void *, drive_number, eka2l1::drive_action) {
        ++removed_calls;
    }, nullptr);
    const auto active = io.register_drive_change_notify([&](void *, drive_number drv, eka2l1::drive_action) {
        REQUIRE(drv == drive_c);
        ++active_calls;
    }, nullptr);

    REQUIRE(io.mount_physical_path(drive_c, drive_media::physical, io_attrib_internal, eka2l1::host_path{"."}));
    REQUIRE(removed_calls == 1);
    REQUIRE(active_calls == 1);
    REQUIRE(io.remove_drive_change_notify(removed));
    REQUIRE(io.unmount(drive_c));
    REQUIRE(io.mount_physical_path(drive_c, drive_media::physical, io_attrib_internal, eka2l1::host_path{"."}));
    REQUIRE(removed_calls == 1);
    REQUIRE(active_calls == 3);

    REQUIRE(io.remove_drive_change_notify(active));
    REQUIRE(io.unmount(drive_c));
    REQUIRE(io.mount_physical_path(drive_c, drive_media::physical, io_attrib_internal, eka2l1::host_path{"."}));
    REQUIRE(active_calls == 3);
}

TEST_CASE("get_physical", "vfs") {
    eka2l1::io_system io;
    io_scope_guard guard(io);

    // Get physical
    io.mount_physical_path(drive_number::drive_a, drive_media::physical, io_attrib_internal,
        eka2l1::host_path{"drive_a"});
    io.mount_physical_path(drive_number::drive_b, drive_media::physical, io_attrib_internal,
        eka2l1::host_path{"drive_b"});

    const auto actual_path_a = io.get_raw_path(eka2l1::guest_path{u"A:\\Despacito2Leak"});
    const auto actual_path_b = io.get_raw_path(eka2l1::guest_path{u"B:\\Despacito3Leak"});

    REQUIRE(actual_path_a);
    REQUIRE(actual_path_b);

    REQUIRE(*actual_path_a == (eka2l1::host_path("drive_a") / "Despacito2Leak"));

    REQUIRE(*actual_path_b == (eka2l1::host_path("drive_b") / "Despacito3Leak"));
}

TEST_CASE("open_file_the_host_refuses", "vfs") {
    eka2l1::io_system io;
    io_scope_guard guard(io);

    io.mount_physical_path(drive_number::drive_a, drive_media::physical, io_attrib_internal,
        eka2l1::host_path{"."});

    // The parent directory does not exist, so the host refuses the handle.
    // RFile::Replace answers KErrPathNotFound there; the file server never hands
    // back a file object with nothing behind it.
    REQUIRE(io.open_file(eka2l1::guest_path{u"A:\\NoSuchFolder\\NotHere.txt"}, WRITE_MODE | BIN_MODE) == nullptr);
}

TEST_CASE("physical_filesystem_is_case_insensitive_but_preserves_entry_case", "vfs") {
    const std::string root = "vfs_case_preserving";
    eka2l1::common::delete_folder(eka2l1::host_path{root});
    eka2l1::common::create_directories(eka2l1::host_path{eka2l1::add_path(root, "GameData")});

    {
        std::ofstream settings(eka2l1::add_path(root, "GameData/Settings.dat"), std::ios::binary);
        settings.put('x');
    }

    eka2l1::io_system io;
    io_scope_guard guard(io);
    REQUIRE(io.mount_physical_path(drive_number::drive_a, drive_media::physical, io_attrib_internal,
        eka2l1::host_path{root}));

    const auto resolved = io.get_raw_path(eka2l1::guest_path{u"A:\\gamedata\\settings.dat"});
    REQUIRE(resolved);
    REQUIRE(eka2l1::common::exists(eka2l1::host_path{eka2l1::common::ucs2_to_utf8(*resolved)}));

    auto dir = io.open_dir(eka2l1::guest_path{u"A:\\GAMEDATA\\*.DAT"}, {}, io_attrib_include_file);
    REQUIRE(dir);
    const auto entry = dir->get_next_entry();
    REQUIRE(entry);
    REQUIRE(entry->name.utf16() == u"Settings.dat");

    const auto new_file = io.get_raw_path(eka2l1::guest_path{u"A:\\gamedata\\NewSave.Dat"});
    REQUIRE(new_file);
    REQUIRE(new_file->filename().utf8() == "NewSave.Dat");

    auto save = io.open_file(eka2l1::guest_path{u"a:/GAMEDATA/NewSave.Dat"}, WRITE_MODE | BIN_MODE);
    REQUIRE(save);
    const char content[] = "saved";
    REQUIRE(save->write_file(content, 1, sizeof(content)) == sizeof(content));
    save.reset();
    REQUIRE(io.exist(eka2l1::guest_path{u"A:\\gamedata\\NEWSAVE.DAT"}));
    REQUIRE(io.rename(eka2l1::guest_path{u"a:/gamedata/newsave.dat"},
        eka2l1::guest_path{u"A:\\GAMEDATA\\Renamed.Dat"}));
    REQUIRE_FALSE(io.exist(eka2l1::guest_path{u"A:\\GameData\\NewSave.Dat"}));
    REQUIRE(eka2l1::common::exists(eka2l1::host_path{root}.join("GameData/Renamed.Dat")));
    REQUIRE(io.delete_entry(eka2l1::guest_path{u"a:/gamedata/RENAMED.DAT"}));
    REQUIRE_FALSE(io.exist(eka2l1::guest_path{u"A:\\GameData\\Renamed.Dat"}));

    eka2l1::common::delete_folder(eka2l1::host_path{root});
}

namespace {
    struct test_zip_entry {
        std::string name;
        std::vector<std::uint8_t> data;
        bool deflate = true;
        bool corrupt_crc = false;
        std::vector<std::uint8_t> cd_extra;
    };

    void append_u16(std::vector<std::uint8_t> &out, const std::uint16_t v) {
        out.push_back(static_cast<std::uint8_t>(v & 0xFF));
        out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFF));
    }

    void append_u32(std::vector<std::uint8_t> &out, const std::uint32_t v) {
        out.push_back(static_cast<std::uint8_t>(v & 0xFF));
        out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFF));
        out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFF));
        out.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFF));
    }

    std::vector<std::uint8_t> raw_deflate(const std::vector<std::uint8_t> &src) {
        z_stream zs{};
        REQUIRE(deflateInit2(&zs, 6, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) == Z_OK);
        std::vector<std::uint8_t> dst(deflateBound(&zs, static_cast<uLong>(src.size())) + 16);
        zs.next_in = const_cast<Bytef *>(src.data());
        zs.avail_in = static_cast<uInt>(src.size());
        zs.next_out = dst.data();
        zs.avail_out = static_cast<uInt>(dst.size());
        REQUIRE(deflate(&zs, Z_FINISH) == Z_STREAM_END);
        dst.resize(zs.total_out);
        deflateEnd(&zs);
        return dst;
    }

    std::vector<std::uint8_t> gzip_compress(const std::vector<std::uint8_t> &src) {
        z_stream zs{};
        REQUIRE(deflateInit2(&zs, 6, Z_DEFLATED, 16 + MAX_WBITS, 8, Z_DEFAULT_STRATEGY) == Z_OK);
        std::vector<std::uint8_t> dst(deflateBound(&zs, static_cast<uLong>(src.size())) + 64);
        zs.next_in = const_cast<Bytef *>(src.data());
        zs.avail_in = static_cast<uInt>(src.size());
        zs.next_out = dst.data();
        zs.avail_out = static_cast<uInt>(dst.size());
        REQUIRE(deflate(&zs, Z_FINISH) == Z_STREAM_END);
        dst.resize(zs.total_out);
        deflateEnd(&zs);
        return dst;
    }

    std::vector<std::uint8_t> build_test_zip(const std::vector<test_zip_entry> &entries) {
        std::vector<std::uint8_t> out;
        std::vector<std::uint8_t> cd;

        for (const auto &e : entries) {
            const std::uint32_t local_off = static_cast<std::uint32_t>(out.size());
            const std::uint16_t method = e.deflate ? 8 : 0;
            const std::vector<std::uint8_t> payload = e.deflate ? raw_deflate(e.data) : e.data;
            std::uint32_t crc = static_cast<std::uint32_t>(
                ::crc32(0L, e.data.data(), static_cast<uInt>(e.data.size())));
            if (e.corrupt_crc) {
                crc ^= 0x12345678U;
            }

            // Local file header
            append_u32(out, 0x04034B50U);
            append_u16(out, 20);
            append_u16(out, 0);
            append_u16(out, method);
            append_u16(out, 0);
            append_u16(out, 0x3821); // 2008-01-01
            append_u32(out, crc);
            append_u32(out, static_cast<std::uint32_t>(payload.size()));
            append_u32(out, static_cast<std::uint32_t>(e.data.size()));
            append_u16(out, static_cast<std::uint16_t>(e.name.size()));
            append_u16(out, 0);
            out.insert(out.end(), e.name.begin(), e.name.end());
            out.insert(out.end(), payload.begin(), payload.end());

            // Central directory header
            append_u32(cd, 0x02014B50U);
            append_u16(cd, 20);
            append_u16(cd, 20);
            append_u16(cd, 0);
            append_u16(cd, method);
            append_u16(cd, 0);
            append_u16(cd, 0x3821);
            append_u32(cd, crc);
            append_u32(cd, static_cast<std::uint32_t>(payload.size()));
            append_u32(cd, static_cast<std::uint32_t>(e.data.size()));
            append_u16(cd, static_cast<std::uint16_t>(e.name.size()));
            append_u16(cd, static_cast<std::uint16_t>(e.cd_extra.size()));
            append_u16(cd, 0);
            append_u16(cd, 0);
            append_u16(cd, 0);
            append_u32(cd, 0);
            append_u32(cd, local_off);
            cd.insert(cd.end(), e.name.begin(), e.name.end());
            cd.insert(cd.end(), e.cd_extra.begin(), e.cd_extra.end());
        }

        const std::uint32_t cd_off = static_cast<std::uint32_t>(out.size());
        out.insert(out.end(), cd.begin(), cd.end());

        // End of Central Directory
        append_u32(out, 0x06054B50U);
        append_u16(out, 0);
        append_u16(out, 0);
        append_u16(out, static_cast<std::uint16_t>(entries.size()));
        append_u16(out, static_cast<std::uint16_t>(entries.size()));
        append_u32(out, static_cast<std::uint32_t>(cd.size()));
        append_u32(out, cd_off);
        append_u16(out, 0);
        return out;
    }

    std::vector<std::uint8_t> make_uid_payload(const std::uint32_t u1, const std::uint32_t u2,
        const std::uint32_t u3, const std::size_t extra_bytes = 64) {
        std::array<std::uint32_t, 4> hdr{ u1, u2, u3, 0 };
        hdr[3] = eka2l1::crypt::calculate_checked_uid_checksum(hdr.data());
        std::vector<std::uint8_t> out(sizeof(hdr) + extra_bytes);
        std::memcpy(out.data(), hdr.data(), sizeof(hdr));
        for (std::size_t i = 0; i < extra_bytes; ++i) {
            out[sizeof(hdr) + i] = static_cast<std::uint8_t>((i * 37 + 13) & 0xFF);
        }
        return out;
    }

    std::vector<std::uint8_t> build_synthetic_rom_image(const std::map<std::string, std::vector<std::uint8_t>> &files,
        const std::uint32_t rom_base = 0x80000000U) {
        struct node {
            std::map<std::string, node> dirs;
            std::map<std::string, std::vector<std::uint8_t>> files;
        };
        node root;
        for (const auto &[path, data] : files) {
            node *cur = &root;
            std::size_t pos = 0;
            while (true) {
                const std::size_t slash = path.find('/', pos);
                if (slash == std::string::npos) {
                    cur->files[path.substr(pos)] = data;
                    break;
                }
                cur = &cur->dirs[path.substr(pos, slash - pos)];
                pos = slash + 1;
            }
        }

        std::vector<std::uint8_t> buf(512, 0);
        std::map<const std::vector<std::uint8_t> *, std::uint32_t> file_addrs;
        auto write_payloads = [&](auto &&self, const node &n) -> void {
            for (const auto &[name, data] : n.files) {
                while (buf.size() % 4 != 0) buf.push_back(0);
                file_addrs[&data] = rom_base + static_cast<std::uint32_t>(buf.size());
                buf.insert(buf.end(), data.begin(), data.end());
            }
            for (const auto &[name, sub] : n.dirs) {
                self(self, sub);
            }
        };
        write_payloads(write_payloads, root);

        auto write_dir = [&](auto &&self, const node &n) -> std::uint32_t {
            std::map<std::string, std::uint32_t> subdir_addrs;
            for (const auto &[name, sub] : n.dirs) {
                subdir_addrs[name] = self(self, sub);
            }
            while (buf.size() % 4 != 0) buf.push_back(0);
            const std::uint32_t dir_off = static_cast<std::uint32_t>(buf.size());
            std::vector<std::uint8_t> entries_blob;
            auto add_entry = [&](const std::string &name, const std::uint32_t sz, const std::uint32_t addr,
                                 const std::uint8_t attrib) {
                append_u32(entries_blob, sz);
                append_u32(entries_blob, addr);
                entries_blob.push_back(attrib);
                entries_blob.push_back(static_cast<std::uint8_t>(name.size()));
                for (const char c : name) {
                    append_u16(entries_blob, static_cast<std::uint16_t>(static_cast<unsigned char>(c)));
                }
                if ((4 + entries_blob.size()) % 4 != 0) {
                    append_u16(entries_blob, 0);
                }
            };
            for (const auto &[name, addr] : subdir_addrs) {
                add_entry(name, 0, addr, 0x10);
            }
            for (const auto &[name, data] : n.files) {
                add_entry(name, static_cast<std::uint32_t>(data.size()), file_addrs.at(&data), 0x01);
            }
            const std::uint32_t dsize = static_cast<std::uint32_t>(4 + entries_blob.size());
            append_u32(buf, dsize);
            buf.insert(buf.end(), entries_blob.begin(), entries_blob.end());
            return rom_base + dir_off;
        };

        const std::uint32_t root_dir_addr = write_dir(write_dir, root);
        while (buf.size() % 4 != 0) buf.push_back(0);
        const std::uint32_t rdl_addr = rom_base + static_cast<std::uint32_t>(buf.size());
        append_u32(buf, 1);
        append_u32(buf, 0);
        append_u32(buf, root_dir_addr);

        const std::uint32_t rom_size = static_cast<std::uint32_t>(buf.size());
        std::memcpy(buf.data() + 140, &rom_base, 4);
        std::memcpy(buf.data() + 144, &rom_size, 4);
        std::memcpy(buf.data() + 148, &rdl_addr, 4);
        return buf;
    }
}

TEST_CASE("rom_filesystem_pkzip_rofs_and_rom_fallback", "vfs") {
    const std::string root = "vfs_rofs_pkzip_test";
    const std::string zroot = eka2l1::add_path(root, "z");
    const std::string rofs_dir = eka2l1::add_path(root, "rofs_readonly");
    eka2l1::common::delete_folder(eka2l1::host_path{root});
    eka2l1::common::create_directories(eka2l1::host_path{eka2l1::add_path(zroot, "rm-409")});
    eka2l1::common::create_directories(eka2l1::host_path{rofs_dir});

    const auto rom_only_uid = make_uid_payload(0x10000079, 0x1000008D, 0x20001111, 128);
    const auto rofs_deflate_uid = make_uid_payload(0x10000079, 0x1000008D, 0x20002222, 256);
    const auto rofs_other_uid = make_uid_payload(0x10000079, 0x1000008D, 0x20009999, 256);
    std::vector<std::uint8_t> seek_pattern(100 * 1024);
    for (std::size_t i = 0; i < seek_pattern.size(); ++i) {
        seek_pattern[i] = static_cast<std::uint8_t>((i * 73 + (i >> 8)) & 0xFF);
    }

    const auto rom_img = build_synthetic_rom_image({
        { "rootfile.txt", { 'R', 'O', 'M', '!' } },
        { "sys/bin/rom_only.dll", rom_only_uid },
        { "romonly/nested.dat", { 1, 2, 3, 4, 5 } },
    });
    eka2l1::common::ro_buf_stream rom_stream(const_cast<std::uint8_t *>(rom_img.data()), rom_img.size());
    auto rom_parsed = eka2l1::loader::load_rom(&rom_stream);
    REQUIRE(rom_parsed.has_value());

    std::vector<std::uint8_t> cached_uid_extra;
    append_u16(cached_uid_extra, 0x5953);
    append_u16(cached_uid_extra, 16);
    append_u32(cached_uid_extra, 0x10000079);
    append_u32(cached_uid_extra, 0x1000008D);
    append_u32(cached_uid_extra, 0x20003333);
    append_u32(cached_uid_extra, 0x20007777); // cached E32Image V-header secure_id != uid3
    std::vector<std::uint8_t> cached_uid_v1_extra;
    append_u16(cached_uid_v1_extra, 0x5953);
    append_u16(cached_uid_v1_extra, 12);
    append_u32(cached_uid_v1_extra, 0x10000079);
    append_u32(cached_uid_v1_extra, 0x1000008D);
    append_u32(cached_uid_v1_extra, 0x20004444);
    std::vector<std::uint8_t> no_uid_extra;
    append_u16(no_uid_extra, 0x5953);
    append_u16(no_uid_extra, 0);

    const auto zip_bytes = build_test_zip({
        { "resource/versions/sw.txt", { 'R', 'M', '-', '4', '0', '9' }, true, false, {} },
        { "sys/bin/rofs_typed.dll", rofs_deflate_uid, true, false, {} },
        { "sys/bin/rofs_cached_uid.dll", { 0, 1, 2, 3 }, true, true, cached_uid_extra }, // corrupt CRC proves CD cache avoids payload read
        { "sys/bin/rofs_cached_uid12.dll", { 4, 5, 6, 7 }, true, true, cached_uid_v1_extra },
        { "sys/bin/rofs_wrong_uid.dll", rofs_other_uid, true, false, no_uid_extra },
        { "sys/bin/rofs_store.bin", { 'S', 'T', 'O', 'R', 'E' }, false, false, {} },
        { "resource/data/empty.bin", {}, true, false, {} },
        { "resource/data/seektest.bin", seek_pattern, true, false, {} },
        { "resource/data/badcrc.bin", { 9, 8, 7, 6, 5, 4 }, true, true, {} },
    });

    const std::string zip_path = eka2l1::add_path(rofs_dir, "symbian_rofs.zip");
    {
        std::ofstream zf(zip_path, std::ios::binary);
        zf.write(reinterpret_cast<const char *>(zip_bytes.data()), static_cast<std::streamsize>(zip_bytes.size()));
    }
#if !EKA2L1_PLATFORM(WIN32)
    ::chmod(zip_path.c_str(), 0444);
#endif
    {
        std::ofstream ptr_file(eka2l1::add_path(zroot, "rm-409.rpkg.path"), std::ios::binary);
        ptr_file << zip_path << "\n";
    }

    eka2l1::io_system io;
    auto rom_fs = eka2l1::create_rom_filesystem(&(*rom_parsed), nullptr, epocver::epoc93fp2, "RM-409");
    io.add_filesystem(rom_fs);
    REQUIRE(io.mount_physical_path(drive_z, drive_media::rom, io_attrib_internal | io_attrib_write_protected,
        eka2l1::host_path{zroot}));

    // 1. ROM-fallback completeness (files, nested dirs, top-level root files, EKA2 system/libs remap)
    REQUIRE(io.exist(eka2l1::guest_path{u"Z:\\"}));
    REQUIRE(io.exist(eka2l1::guest_path{u"Z:\\rootfile.txt"}));
    REQUIRE(io.exist(eka2l1::guest_path{u"Z:\\romonly"}));
    REQUIRE(io.exist(eka2l1::guest_path{u"Z:\\romonly\\nested.dat"}));
    REQUIRE(io.exist(eka2l1::guest_path{u"Z:\\sys\\bin\\rom_only.dll"}));
    REQUIRE(io.exist(eka2l1::guest_path{u"Z:\\System\\Libs\\rom_only.dll"}));
    REQUIRE(io.is_entry_in_rom(eka2l1::guest_path{u"Z:\\sys\\bin\\rom_only.dll"}));
    REQUIRE_FALSE(io.is_entry_in_rom(eka2l1::guest_path{u"Z:\\sys\\bin\\rofs_typed.dll"}));

    const auto rom_dir_info = io.get_entry_info(eka2l1::guest_path{u"Z:\\romonly"});
    REQUIRE(rom_dir_info.has_value());
    REQUIRE(rom_dir_info->type == eka2l1::io_component_type::dir);
    REQUIRE(io.is_directory(eka2l1::guest_path{u"Z:\\romonly"}));

    const auto rom_file_info = io.get_entry_info(eka2l1::guest_path{u"Z:\\sys\\bin\\rom_only.dll"});
    REQUIRE(rom_file_info.has_value());
    REQUIRE(rom_file_info->type == eka2l1::io_component_type::file);
    REQUIRE(rom_file_info->size == rom_only_uid.size());

    // 2. PKZIP ROFS via .rpkg.path pointer (DEFLATE, STORE, empty, seek, CRC failure)
    REQUIRE(io.exist(eka2l1::guest_path{u"Z:\\RESOURCE\\VERSIONS\\SW.TXT"}));
    REQUIRE(io.exist(eka2l1::guest_path{u"Z:\\System\\Libs\\rofs_typed.dll"}));
    {
        auto f = io.open_file(eka2l1::guest_path{u"Z:\\resource\\versions\\sw.txt"}, READ_MODE | BIN_MODE);
        REQUIRE(f != nullptr);
        std::string txt(static_cast<std::size_t>(f->size()), '\0');
        REQUIRE(f->read_file(txt.data(), 1, static_cast<std::uint32_t>(txt.size())) == 6);
        REQUIRE(txt == "RM-409");
    }
    {
        auto f = io.open_file(eka2l1::guest_path{u"Z:\\sys\\bin\\rofs_store.bin"}, READ_MODE | BIN_MODE);
        REQUIRE(f != nullptr);
        std::string txt(5, '\0');
        REQUIRE(f->read_file(txt.data(), 1, 5) == 5);
        REQUIRE(txt == "STORE");
    }
    {
        auto f = io.open_file(eka2l1::guest_path{u"Z:\\resource\\data\\empty.bin"}, READ_MODE | BIN_MODE);
        REQUIRE(f != nullptr);
        REQUIRE(f->size() == 0);
        char b = 0;
        REQUIRE(f->read_file(&b, 1, 1) == 0);
    }
    {
        auto f = io.open_file(eka2l1::guest_path{u"Z:\\resource\\data\\seektest.bin"}, READ_MODE | BIN_MODE);
        REQUIRE(f != nullptr);
        REQUIRE(f->size() == seek_pattern.size());
        std::vector<std::uint8_t> slice(512);
        REQUIRE(f->seek(40960, eka2l1::file_seek_mode::beg) == 40960);
        REQUIRE(f->read_file(slice.data(), 1, 512) == 512);
        REQUIRE(std::memcmp(slice.data(), seek_pattern.data() + 40960, 512) == 0);
        REQUIRE(f->seek(-128, eka2l1::file_seek_mode::end) == seek_pattern.size() - 128);
        std::vector<std::uint8_t> tail(128);
        REQUIRE(f->read_file(tail.data(), 1, 128) == 128);
        REQUIRE(std::memcmp(tail.data(), seek_pattern.data() + seek_pattern.size() - 128, 128) == 0);
    }
    {
        auto bad = io.open_file(eka2l1::guest_path{u"Z:\\resource\\data\\badcrc.bin"}, READ_MODE | BIN_MODE);
        REQUIRE(bad != nullptr);
        std::uint8_t buf[6]{};
        REQUIRE(bad->read_file(buf, 1, 6) == 0);
    }

    // 3. Merged directory listing (ROFS + ROM) and UID filtering on DEFLATE ZIP entries
    {
        auto dir = io.open_dir(eka2l1::guest_path{u"Z:\\sys\\bin\\"}, {}, io_attrib_include_file);
        REQUIRE(dir != nullptr);
        std::set<std::string> names;
        while (auto e = dir->get_next_entry()) {
            names.insert(e->name.utf8());
        }
        REQUIRE(names == std::set<std::string>{ "rofs_cached_uid.dll", "rofs_cached_uid12.dll", "rofs_store.bin", "rofs_typed.dll", "rofs_wrong_uid.dll", "rom_only.dll" });
    }
    {
        auto dir = io.open_dir(eka2l1::guest_path{u"Z:\\sys\\bin\\"},
            { 0x10000079, 0x1000008D, 0x20002222 }, io_attrib_include_file | io_attrib_allow_uid);
        REQUIRE(dir != nullptr);
        std::vector<std::string> matched;
        while (auto e = dir->get_next_entry()) {
            matched.push_back(e->name.utf8());
        }
        REQUIRE(matched == std::vector<std::string>{ "rofs_typed.dll" });
    }
    {
        // Central Directory 0x5953 extra field matches UID without inflating/reading entry payload
        auto dir = io.open_dir(eka2l1::guest_path{u"Z:\\sys\\bin\\"},
            { 0x10000079, 0x1000008D, 0x20003333 }, io_attrib_include_file | io_attrib_allow_uid);
        REQUIRE(dir != nullptr);
        std::vector<std::string> matched;
        while (auto e = dir->get_next_entry()) {
            matched.push_back(e->name.utf8());
        }
        REQUIRE(matched == std::vector<std::string>{ "rofs_cached_uid.dll" });
    }
    {
        auto root_dir = io.open_dir(eka2l1::guest_path{u"Z:\\"}, {}, io_attrib_include_file | io_attrib_include_dir);
        REQUIRE(root_dir != nullptr);
        std::set<std::string> names;
        while (auto e = root_dir->get_next_entry()) {
            names.insert(e->name.utf8());
        }
        REQUIRE(names.count("resource") == 1);
        REQUIRE(names.count("sys") == 1);
        REQUIRE(names.count("romonly") == 1);
        REQUIRE(names.count("rootfile.txt") == 1);
    }

    // 4. get_raw_path materializes DEFLATE entry cleanly, rejects corrupt CRC without leaving partial files,
    // and preserves canonical/existing directory casing instead of creating duplicate uppercase folders.
    {
        const auto raw_p = io.get_raw_path(eka2l1::guest_path{u"Z:\\resource\\versions\\sw.txt"});
        REQUIRE(raw_p.has_value());
        REQUIRE(eka2l1::common::exists(*raw_p));
        std::ifstream ifs(raw_p->utf8(), std::ios::binary);
        std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        REQUIRE(content == "RM-409");
    }
    {
        const auto bad_raw = io.get_raw_path(eka2l1::guest_path{u"Z:\\resource\\data\\badcrc.bin"});
        REQUIRE_FALSE(bad_raw.has_value());
        REQUIRE_FALSE(eka2l1::common::exists(eka2l1::host_path{eka2l1::add_path(zroot, "rm-409/resource/data/badcrc.bin")}));
        auto bad_again = io.open_file(eka2l1::guest_path{u"Z:\\resource\\data\\badcrc.bin"}, READ_MODE | BIN_MODE);
        REQUIRE(bad_again != nullptr);
        std::uint8_t buf[6]{};
        REQUIRE(bad_again->read_file(buf, 1, 6) == 0);
    }
    {
        // Pre-create lowercase sys/bin and verify uppercase ROM get_raw_path folds into it.
        eka2l1::common::create_directories(eka2l1::host_path{eka2l1::add_path(zroot, "rm-409/sys/bin")});
        const auto folded = io.get_raw_path(eka2l1::guest_path{u"Z:\\SYS\\BIN\\ROM_ONLY.DLL"});
        REQUIRE(folded.has_value());
        REQUIRE_FALSE(eka2l1::common::exists(eka2l1::host_path{eka2l1::add_path(zroot, "rm-409/SYS")}));
    }

    // 5. entry_info propagates Central Directory 0x5953 cached UIDs and E32Image SID so EFSRV
    // build_symbian_entry and sis_script_interpreter::read_executable_sid avoid inflating ROFS
    // entries (proven via corrupt-CRC entry rofs_cached_uid.dll).
    {
        auto cached_info = io.get_entry_info(eka2l1::guest_path{u"Z:\\sys\\bin\\rofs_cached_uid.dll"});
        REQUIRE(cached_info.has_value());
        REQUIRE(cached_info->has_cached_uids);
        REQUIRE(cached_info->cached_uids == std::array<std::uint32_t, 3>{ 0x10000079U, 0x1000008DU, 0x20003333U });
        REQUIRE(cached_info->has_cached_sid);
        REQUIRE(cached_info->cached_sid == 0x20007777U);

        eka2l1::epoc::fs::entry sym_entry{};
        eka2l1::epoc::fs::build_symbian_entry_from_emulator_entry(&io, *cached_info, sym_entry);
        REQUIRE(sym_entry.uid1 == 0x10000079U);
        REQUIRE(sym_entry.uid2 == 0x1000008DU);
        REQUIRE(sym_entry.uid3 == 0x20003333U);

        // 12-byte 0x5953 caches UIDs but leaves has_cached_sid == false
        auto cached12_info = io.get_entry_info(eka2l1::guest_path{u"Z:\\sys\\bin\\rofs_cached_uid12.dll"});
        REQUIRE(cached12_info.has_value());
        REQUIRE(cached12_info->has_cached_uids);
        REQUIRE(cached12_info->cached_uids == std::array<std::uint32_t, 3>{ 0x10000079U, 0x1000008DU, 0x20004444U });
        REQUIRE_FALSE(cached12_info->has_cached_sid);

        auto no_uid_info = io.get_entry_info(eka2l1::guest_path{u"Z:\\sys\\bin\\rofs_wrong_uid.dll"});
        REQUIRE(no_uid_info.has_value());
        REQUIRE(no_uid_info->has_cached_uids);
        REQUIRE(no_uid_info->cached_uids == std::array<std::uint32_t, 3>{ 0U, 0U, 0U });
        REQUIRE(no_uid_info->has_cached_sid);
        REQUIRE(no_uid_info->cached_sid == 0U);
        eka2l1::epoc::fs::entry sym_no_uid{};
        eka2l1::epoc::fs::build_symbian_entry_from_emulator_entry(&io, *no_uid_info, sym_no_uid);
        REQUIRE(sym_no_uid.uid1 == 0U);
        REQUIRE(sym_no_uid.uid2 == 0U);
        REQUIRE(sym_no_uid.uid3 == 0U);
    }

#if !EKA2L1_PLATFORM(WIN32)
    ::chmod(zip_path.c_str(), 0644);
#endif
    eka2l1::common::delete_folder(eka2l1::host_path{root});
}

TEST_CASE("rom_loader_transparent_gzip_and_path_pointer", "vfs") {
    const std::string root = "vfs_gzip_rom_test";
    eka2l1::common::delete_folder(eka2l1::host_path{root});
    eka2l1::common::create_directories(eka2l1::host_path{root});

    const auto rom_img = build_synthetic_rom_image({
        { "sys/bin/euser.dll", { 0x45, 0x50, 0x4F, 0x43, 1, 2, 3, 4 } },
        { "resource/test.dat", { 0xDE, 0xAD, 0xBE, 0xEF } },
    });
    const auto rom_gz = gzip_compress(rom_img);

    const std::string raw_path = eka2l1::add_path(root, "raw.rom");
    const std::string gz_path = eka2l1::add_path(root, "compressed.rom");
    const std::string ptr_base = eka2l1::add_path(root, "SYM.ROM");
    const std::string corrupt_path = eka2l1::add_path(root, "corrupt.rom");

    {
        std::ofstream f(raw_path, std::ios::binary);
        f.write(reinterpret_cast<const char *>(rom_img.data()), static_cast<std::streamsize>(rom_img.size()));
    }
    {
        std::ofstream f(gz_path, std::ios::binary);
        f.write(reinterpret_cast<const char *>(rom_gz.data()), static_cast<std::streamsize>(rom_gz.size()));
    }
    {
        std::ofstream f(ptr_base + ".path", std::ios::binary);
        f << gz_path << "\n";
    }
    {
        std::ofstream f(corrupt_path, std::ios::binary);
        f.write(reinterpret_cast<const char *>(rom_gz.data()), static_cast<std::streamsize>(rom_gz.size() / 2));
    }

    REQUIRE_FALSE(eka2l1::loader::is_gzip_file(eka2l1::host_path{raw_path}));
    REQUIRE(eka2l1::loader::is_gzip_file(eka2l1::host_path{gz_path}));
    REQUIRE(eka2l1::loader::is_gzip_file(eka2l1::host_path{ptr_base}));
    REQUIRE(eka2l1::loader::resolve_rom_source_path(eka2l1::host_path{ptr_base}) == eka2l1::host_path{gz_path});

    void *buf = nullptr;
    std::size_t sz = 0;
    std::size_t cap = 0;
    REQUIRE(eka2l1::loader::load_rom_file_to_memory(eka2l1::host_path{ptr_base}, buf, sz, cap));
    REQUIRE(sz == rom_img.size());
    REQUIRE(std::memcmp(buf, rom_img.data(), sz) == 0);

    eka2l1::common::ro_buf_stream bstream(static_cast<std::uint8_t *>(buf), sz);
    auto parsed = eka2l1::loader::load_rom(&bstream);
    REQUIRE(parsed.has_value());
    REQUIRE(parsed->burn_tree_find_entry(eka2l1::guest_path{u"Z:\\sys\\bin\\euser.dll"}).has_value());
    eka2l1::common::unmap_memory(buf, cap);

    // Raw ROM via load_rom_file_to_memory
    REQUIRE(eka2l1::loader::load_rom_file_to_memory(eka2l1::host_path{raw_path}, buf, sz, cap));
    REQUIRE(sz == rom_img.size());
    REQUIRE(std::memcmp(buf, rom_img.data(), sz) == 0);
    eka2l1::common::unmap_memory(buf, cap);

    // Truncated gzip ROM must fail cleanly
    REQUIRE_FALSE(eka2l1::loader::load_rom_file_to_memory(eka2l1::host_path{corrupt_path}, buf, sz, cap));
    REQUIRE(buf == nullptr);

    // Trailing non-gzip garbage after a valid gzip member must fail cleanly
    {
        const std::string trailing_path = eka2l1::add_path(root, "trailing.rom");
        std::ofstream f(trailing_path, std::ios::binary);
        f.write(reinterpret_cast<const char *>(rom_gz.data()), static_cast<std::streamsize>(rom_gz.size()));
        const char junk[4] = { 'B', 'A', 'D', '!' };
        f.write(junk, sizeof(junk));
        f.close();
        REQUIRE_FALSE(eka2l1::loader::load_rom_file_to_memory(eka2l1::host_path{trailing_path}, buf, sz, cap));
        REQUIRE(buf == nullptr);
    }

    // Multi-member gzip ROM must inflate cleanly
    {
        const std::size_t split = rom_img.size() / 2;
        const auto gz_a = gzip_compress(std::vector<std::uint8_t>(rom_img.begin(), rom_img.begin() + split));
        const auto gz_b = gzip_compress(std::vector<std::uint8_t>(rom_img.begin() + split, rom_img.end()));
        const std::string multi_path = eka2l1::add_path(root, "multi.rom");
        std::ofstream f(multi_path, std::ios::binary);
        f.write(reinterpret_cast<const char *>(gz_a.data()), static_cast<std::streamsize>(gz_a.size()));
        f.write(reinterpret_cast<const char *>(gz_b.data()), static_cast<std::streamsize>(gz_b.size()));
        f.close();
        REQUIRE(eka2l1::loader::load_rom_file_to_memory(eka2l1::host_path{multi_path}, buf, sz, cap));
        REQUIRE(sz == rom_img.size());
        REQUIRE(std::memcmp(buf, rom_img.data(), sz) == 0);
        eka2l1::common::unmap_memory(buf, cap);
    }

    // Single-member gzip ROM whose 8-byte trailer straddles the 256 KiB chunk boundary must NOT double cap
    {
        // Build an incompressible payload (~250 KiB) and pad gzip FEXTRA so total gzip size is
        // 256 KiB + 3 bytes — placing the 8-byte gzip trailer directly across the 256 KiB chunk boundary.
        std::vector<std::uint8_t> big_payload(250 * 1024);
        std::uint32_t rng = 0x12345678U;
        for (auto &b : big_payload) {
            rng = rng * 1664525U + 1013904223U;
            b = static_cast<std::uint8_t>(rng >> 24);
        }
        auto big_gz = gzip_compress(big_payload);
        const std::size_t rem = big_gz.size() % (256 * 1024);
        const std::size_t need = (rem <= 3) ? (3 - rem) : (256 * 1024 + 3 - rem);
        REQUIRE(need >= 2 && need <= 65537);
        {
            std::vector<std::uint8_t> shifted;
            shifted.reserve(big_gz.size() + need);
            shifted.insert(shifted.end(), big_gz.begin(), big_gz.begin() + 10);
            shifted[3] |= 0x04; // FEXTRA
            const std::uint16_t xlen = static_cast<std::uint16_t>(need - 2);
            shifted.push_back(static_cast<std::uint8_t>(xlen & 0xFF));
            shifted.push_back(static_cast<std::uint8_t>((xlen >> 8) & 0xFF));
            shifted.insert(shifted.end(), xlen, 0);
            shifted.insert(shifted.end(), big_gz.begin() + 10, big_gz.end());
            big_gz = std::move(shifted);
        }
        REQUIRE((big_gz.size() % (256 * 1024)) == 3);
        const std::string straddle_path = eka2l1::add_path(root, "straddle.rom");
        {
            std::ofstream f(straddle_path, std::ios::binary);
            f.write(reinterpret_cast<const char *>(big_gz.data()), static_cast<std::streamsize>(big_gz.size()));
        }
        REQUIRE(eka2l1::loader::load_rom_file_to_memory(eka2l1::host_path{straddle_path}, buf, sz, cap));
        REQUIRE(sz == big_payload.size());
        REQUIRE(cap == big_payload.size()); // Exact ISIZE allocation — zero 2x doubling!
        REQUIRE(std::memcmp(buf, big_payload.data(), sz) == 0);
        eka2l1::common::unmap_memory(buf, cap);
    }

    eka2l1::common::delete_folder(eka2l1::host_path{root});
}

namespace {
    std::vector<std::uint8_t> deflate_raw_bytes(const std::uint8_t *src, const std::size_t len) {
        std::vector<std::uint8_t> out(compressBound(static_cast<uLong>(len)) + 32);
        z_stream zs{};
        REQUIRE(deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) == Z_OK);
        zs.next_in = const_cast<Bytef *>(reinterpret_cast<const Bytef *>(src));
        zs.avail_in = static_cast<uInt>(len);
        zs.next_out = out.data();
        zs.avail_out = static_cast<uInt>(out.size());
        REQUIRE(deflate(&zs, Z_FINISH) == Z_STREAM_END);
        out.resize(static_cast<std::size_t>(zs.total_out));
        deflateEnd(&zs);
        return out;
    }

    std::vector<std::uint8_t> build_seekable_rom_container(
        const std::vector<std::uint8_t> &raw_rom,
        const std::uint32_t chunk_size,
        const std::vector<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t>> &meta_records) {
        auto append_u32 = [](std::vector<std::uint8_t> &buf, const std::uint32_t v) {
            buf.push_back(static_cast<std::uint8_t>(v & 0xFF));
            buf.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFF));
            buf.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFF));
            buf.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFF));
        };
        auto append_u64 = [&](std::vector<std::uint8_t> &buf, const std::uint64_t v) {
            append_u32(buf, static_cast<std::uint32_t>(v & 0xFFFFFFFFULL));
            append_u32(buf, static_cast<std::uint32_t>(v >> 32));
        };

        std::uint32_t rom_base = 0;
        std::uint32_t rom_size = 0;
        std::memcpy(&rom_base, raw_rom.data() + 140, 4);
        std::memcpy(&rom_size, raw_rom.data() + 144, 4);

        const std::uint32_t chunk_count = static_cast<std::uint32_t>((raw_rom.size() + chunk_size - 1) / chunk_size);
        const std::uint32_t index_offset = 64;
        const std::uint32_t index_bytes = chunk_count * 16;

        std::vector<std::uint8_t> meta_raw;
        append_u32(meta_raw, static_cast<std::uint32_t>(meta_records.size()));
        for (const auto &r : meta_records) {
            append_u32(meta_raw, std::get<0>(r));
            append_u32(meta_raw, std::get<1>(r));
            append_u32(meta_raw, std::get<2>(r));
            append_u32(meta_raw, std::get<3>(r));
            append_u32(meta_raw, std::get<4>(r));
            append_u32(meta_raw, std::get<5>(r));
        }
        const auto meta_comp = deflate_raw_bytes(meta_raw.data(), meta_raw.size());
        const std::uint32_t meta_offset = index_offset + index_bytes;
        std::uint64_t cur_off = static_cast<std::uint64_t>(meta_offset) + meta_comp.size();

        std::vector<std::tuple<std::uint64_t, std::uint32_t, std::uint32_t>> idx(chunk_count);
        std::vector<std::uint8_t> payloads;

        // Pack chunk 0 first, then remaining chunks in reverse order to test non-sequential physical layout.
        std::vector<std::uint32_t> order;
        order.push_back(0);
        for (std::uint32_t ci = chunk_count; ci-- > 1;) {
            order.push_back(ci);
        }

        for (const std::uint32_t ci : order) {
            const std::size_t off = static_cast<std::size_t>(ci) * chunk_size;
            const std::size_t len = std::min<std::size_t>(chunk_size, raw_rom.size() - off);
            const std::uint8_t *p = raw_rom.data() + off;

            bool all_zero = true;
            bool all_ff = true;
            for (std::size_t j = 0; j < len; ++j) {
                if (p[j] != 0) all_zero = false;
                if (p[j] != 0xFF) all_ff = false;
            }
            if (all_zero) {
                idx[ci] = { 0, 0, 2 };
            } else if (all_ff) {
                idx[ci] = { 0, 0, 3 };
            } else {
                const auto comp = deflate_raw_bytes(p, len);
                if (comp.size() < len) {
                    idx[ci] = { cur_off, static_cast<std::uint32_t>(comp.size()), 1 };
                    payloads.insert(payloads.end(), comp.begin(), comp.end());
                    cur_off += comp.size();
                } else {
                    idx[ci] = { cur_off, static_cast<std::uint32_t>(len), 0 };
                    payloads.insert(payloads.end(), p, p + len);
                    cur_off += len;
                }
            }
        }

        const std::uint32_t crc = static_cast<std::uint32_t>(
            ::crc32(0L, raw_rom.data(), static_cast<uInt>(raw_rom.size())));

        std::vector<std::uint8_t> out;
        out.insert(out.end(), eka2l1::loader::SEEKABLE_ROM_MAGIC, eka2l1::loader::SEEKABLE_ROM_MAGIC + 8);
        append_u32(out, eka2l1::loader::SEEKABLE_ROM_VERSION);
        append_u32(out, 0);
        append_u32(out, chunk_size);
        append_u32(out, chunk_count);
        append_u64(out, raw_rom.size());
        append_u32(out, rom_base);
        append_u32(out, rom_size);
        append_u32(out, index_offset);
        append_u32(out, meta_offset);
        append_u32(out, static_cast<std::uint32_t>(meta_comp.size()));
        append_u32(out, static_cast<std::uint32_t>(meta_raw.size()));
        append_u32(out, crc);
        append_u32(out, 0);
        REQUIRE(out.size() == 64);

        for (std::uint32_t ci = 0; ci < chunk_count; ++ci) {
            append_u64(out, std::get<0>(idx[ci]));
            append_u32(out, std::get<1>(idx[ci]));
            append_u32(out, std::get<2>(idx[ci]));
        }
        out.insert(out.end(), meta_comp.begin(), meta_comp.end());
        out.insert(out.end(), payloads.begin(), payloads.end());
        return out;
    }
}

TEST_CASE("seekable_rom_demand_paging_and_cached_metadata", "vfs") {
    const std::string root = "vfs_seekable_rom_test";
    eka2l1::common::delete_folder(eka2l1::host_path{root});
    eka2l1::common::create_directories(eka2l1::host_path{root});

    std::vector<std::uint8_t> hot_span(10000);
    for (std::size_t i = 0; i < hot_span.size(); ++i) {
        hot_span[i] = static_cast<std::uint8_t>((i * 7 + 13) & 0xFF);
    }
    std::vector<std::uint8_t> zero_pad(9000, 0x00);
    std::vector<std::uint8_t> ff_pad(9000, 0xFF);
    std::vector<std::uint8_t> store_blob(9000);
    std::uint32_t rng = 0xCAFEBABEU;
    for (auto &b : store_blob) {
        rng = rng * 1664525U + 1013904223U;
        b = static_cast<std::uint8_t>(rng >> 24);
    }
    std::vector<std::uint8_t> cold_dll(9000, 0x5A);
    const std::uint32_t uids[3] = { 0x10000079U, 0x1000008DU, 0x20007777U };
    const std::uint32_t crc = eka2l1::crypt::calculate_checked_uid_checksum(uids);
    const std::uint32_t e32_flags = 2U << 24;
    const std::uint32_t e32_sid = 0x20008888U;
    std::memcpy(cold_dll.data() + 0, &uids[0], 4);
    std::memcpy(cold_dll.data() + 4, &uids[1], 4);
    std::memcpy(cold_dll.data() + 8, &uids[2], 4);
    std::memcpy(cold_dll.data() + 12, &crc, 4);
    std::memcpy(cold_dll.data() + 16, "EPOC", 4);
    std::memcpy(cold_dll.data() + 44, &e32_flags, 4);
    std::memcpy(cold_dll.data() + 128, &e32_sid, 4);

    const auto raw_rom = build_synthetic_rom_image({
        { "sys/bin/cold_oem.dll", cold_dll },
        { "sys/bin/ff_pad.bin", ff_pad },
        { "sys/bin/hot_span.bin", hot_span },
        { "sys/bin/store_blob.bin", store_blob },
        { "sys/bin/zero_pad.bin", zero_pad },
    });

    eka2l1::common::ro_buf_stream raw_stream(const_cast<std::uint8_t *>(raw_rom.data()), raw_rom.size());
    auto raw_parsed = eka2l1::loader::load_rom(&raw_stream);
    REQUIRE(raw_parsed.has_value());
    const auto cold_ent = raw_parsed->burn_tree_find_entry(eka2l1::guest_path{u"Z:\\sys\\bin\\cold_oem.dll"});
    const auto hot_ent = raw_parsed->burn_tree_find_entry(eka2l1::guest_path{u"Z:\\sys\\bin\\hot_span.bin"});
    const auto ff_ent = raw_parsed->burn_tree_find_entry(eka2l1::guest_path{u"Z:\\sys\\bin\\ff_pad.bin"});
    const auto zero_ent = raw_parsed->burn_tree_find_entry(eka2l1::guest_path{u"Z:\\sys\\bin\\zero_pad.bin"});
    const auto store_ent = raw_parsed->burn_tree_find_entry(eka2l1::guest_path{u"Z:\\sys\\bin\\store_blob.bin"});
    REQUIRE(cold_ent.has_value());
    REQUIRE(hot_ent.has_value());
    REQUIRE(ff_ent.has_value());
    REQUIRE(zero_ent.has_value());
    REQUIRE(store_ent.has_value());

    const std::vector<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t>> meta = {
        { cold_ent->address_lin, uids[0], uids[1], uids[2], e32_sid, 7U },
        { ff_ent->address_lin, 0xFFFFFFFFU, 0xFFFFFFFFU, 0xFFFFFFFFU, 0U, 4U },
        { hot_ent->address_lin, 0xDEADBEEFU, 0xDEADBEEFU, 0xDEADBEEFU, 0U, 4U },
        { store_ent->address_lin, 0xDEADBEEFU, 0xDEADBEEFU, 0xDEADBEEFU, 0U, 4U },
        { zero_ent->address_lin, 0U, 0U, 0U, 0U, 4U },
    };
    const auto seekable = build_seekable_rom_container(raw_rom, 4096, meta);

    const std::string rom_path = eka2l1::add_path(root, "seekable.rom");
    const std::string ptr_path = eka2l1::add_path(root, "SYM.ROM");
    {
        std::ofstream f(rom_path, std::ios::binary);
        f.write(reinterpret_cast<const char *>(seekable.data()), static_cast<std::streamsize>(seekable.size()));
    }
    {
        std::ofstream f(ptr_path + ".path", std::ios::binary);
        f << rom_path << "\n";
    }

    REQUIRE(eka2l1::loader::is_seekable_rom_file(eka2l1::host_path{rom_path}));
    REQUIRE(eka2l1::loader::is_seekable_rom_file(eka2l1::host_path{ptr_path}));
    REQUIRE_FALSE(eka2l1::loader::is_gzip_file(eka2l1::host_path{ptr_path}));

    auto pager = eka2l1::loader::paged_rom::open(eka2l1::host_path{ptr_path});
    REQUIRE(pager != nullptr);
    REQUIRE(pager->raw_size() == raw_rom.size());
    REQUIRE(pager->chunk_size() == 4096);

    auto parsed = eka2l1::loader::load_rom_from_pager(pager.get());
    REQUIRE(parsed.has_value());
    REQUIRE(pager->chunks_loaded_count() == 0);
    REQUIRE(parsed->entry_meta.count(cold_ent->address_lin) == 1);

    // Exercise both flexible and multiple memory models.
    for (const auto model_type : { eka2l1::mem::mem_model_type::flexible, eka2l1::mem::mem_model_type::multiple }) {
        eka2l1::config::state conf;
        eka2l1::memory_system mem(nullptr, &conf, model_type, false);
        void *rom_buf = eka2l1::common::map_memory(raw_rom.size());
        REQUIRE(rom_buf != nullptr);
        REQUIRE(eka2l1::common::commit(rom_buf, raw_rom.size(), prot_read_write));

        const eka2l1::address rom_base = parsed->header.rom_base;
        auto *ctrl = mem.get_control();
        const std::size_t total_pages = (raw_rom.size() + 4095) / 4096;
        for (std::size_t p = 0; p < total_pages;) {
            eka2l1::mem::page_table *pt = ctrl->create_new_page_table();
            REQUIRE(pt != nullptr);
            const eka2l1::address table_base = rom_base + static_cast<eka2l1::address>(p * 4096);
            const std::size_t count = std::min<std::size_t>(pt->count(), total_pages - p);
            for (std::size_t i = 0; i < count; ++i) {
                auto *pi = pt->get_page_info(i);
                pi->host_addr = static_cast<std::uint8_t *>(rom_buf) + (p + i) * 4096;
                pi->perm = prot_read_write_exec;
            }
            ctrl->assign_page_table(pt, table_base, eka2l1::mem::MMU_ASSIGN_GLOBAL);
            p += count;
        }

        pager->bind_target(static_cast<std::uint8_t *>(rom_buf), raw_rom.size());
        ctrl->set_rom_pager(rom_base, static_cast<const std::uint8_t *>(rom_buf), raw_rom.size(),
            pager->chunk_shift(), pager->loaded_bits(), pager->chunk_count(), pager);

        eka2l1::io_system io;
        auto rom_fs = eka2l1::create_rom_filesystem(&(*parsed), &mem, epocver::epoc94, "TEST-1");
        io.add_filesystem(rom_fs);
        const std::string zroot = eka2l1::add_path(root, model_type == eka2l1::mem::mem_model_type::flexible ? "z_flex/" : "z_mul/");
        eka2l1::common::create_directories(eka2l1::host_path{zroot});
        REQUIRE(io.mount_physical_path(drive_z, drive_media::rom, io_attrib_internal | io_attrib_write_protected,
            eka2l1::host_path{zroot}));

        const auto cold_info = io.get_entry_info(eka2l1::guest_path{u"Z:\\sys\\bin\\cold_oem.dll"});
        REQUIRE(cold_info.has_value());
        REQUIRE(cold_info->has_cached_uids);
        REQUIRE(cold_info->cached_uids == std::array<std::uint32_t, 3>{ uids[0], uids[1], uids[2] });
        REQUIRE(cold_info->has_cached_sid);
        REQUIRE(cold_info->cached_sid == e32_sid);

        auto dir = io.open_dir(eka2l1::guest_path{u"Z:\\sys\\bin\\*"}, { uids[0], uids[1], uids[2] },
            io_attrib_include_file | io_attrib_allow_uid);
        REQUIRE(dir != nullptr);
        auto found = dir->get_next_entry();
        REQUIRE(found.has_value());
        REQUIRE(found->name.utf8() == "cold_oem.dll");
        REQUIRE_FALSE(dir->get_next_entry().has_value());
        REQUIRE(pager->chunks_loaded_count() == 0);

        auto hot_file = io.open_file(eka2l1::guest_path{u"Z:\\sys\\bin\\hot_span.bin"}, READ_MODE | BIN_MODE);
        REQUIRE(hot_file != nullptr);
        REQUIRE(pager->chunks_loaded_count() == 0);
        std::vector<std::uint8_t> hot_read(hot_span.size());
        REQUIRE(hot_file->read_file(hot_read.data(), 1, static_cast<std::uint32_t>(hot_read.size())) == hot_span.size());
        REQUIRE(hot_read == hot_span);
        const std::uint32_t after_hot = pager->chunks_loaded_count();
        REQUIRE(after_hot > 0);
        REQUIRE(after_hot < pager->chunk_count());

        // Single-byte get_host_pointer on an unpaged chunk faults that chunk; ensure_rom_host_range
        // across a chunk boundary faults both adjacent chunks cleanly.
        const std::uint32_t cold_chunk_base = (cold_ent->address_lin & ~4095U);
        const std::uint32_t cross_addr = cold_chunk_base + 4094U;
        if (cross_addr + 8 <= rom_base + raw_rom.size()) {
            void *cross_host = ctrl->get_host_pointer(0, cross_addr);
            REQUIRE(cross_host != nullptr);
            REQUIRE(mem.ensure_rom_host_range(cross_host, 8));
            REQUIRE(std::memcmp(cross_host, raw_rom.data() + (cross_addr - rom_base), 8) == 0);
        }

        // Typed ptr<Struct>::get(mem) straddling an unpaged ROM chunk boundary must materialize
        // the entire sizeof(Struct) span across both chunks automatically (no trailing zeroes).
        struct cross_chunk_blob {
            std::uint8_t bytes[32];
        };
        ctrl->clear_rom_pager();
        pager->unbind_target();
        std::memset(rom_buf, 0, raw_rom.size());
        pager->bind_target(static_cast<std::uint8_t *>(rom_buf), raw_rom.size());
        ctrl->set_rom_pager(rom_base, static_cast<const std::uint8_t *>(rom_buf), raw_rom.size(),
            pager->chunk_shift(), pager->loaded_bits(), pager->chunk_count(), pager);
        REQUIRE(pager->chunks_loaded_count() == 0);
        REQUIRE(pager->compressed_bytes_read() == 0);

        const std::uint32_t struct_cross_addr = rom_base + 4096U - 8U;
        const cross_chunk_blob *typed_ptr = eka2l1::ptr<cross_chunk_blob>(struct_cross_addr).get(&mem);
        REQUIRE(typed_ptr != nullptr);
        REQUIRE(std::memcmp(typed_ptr->bytes, raw_rom.data() + (struct_cross_addr - rom_base), sizeof(cross_chunk_blob)) == 0);
        REQUIRE(pager->chunks_loaded_count() == 2);

        // Pre-bound load_rom_from_pager populates target_buf_ directly in a single pass with zero
        // duplicate reads when the header/directory chunks are read afterwards via MMU.
        ctrl->clear_rom_pager();
        pager->unbind_target();
        std::memset(rom_buf, 0, raw_rom.size());
        pager->bind_target(static_cast<std::uint8_t *>(rom_buf), raw_rom.size());
        ctrl->set_rom_pager(rom_base, static_cast<const std::uint8_t *>(rom_buf), raw_rom.size(),
            pager->chunk_shift(), pager->loaded_bits(), pager->chunk_count(), pager);
        auto prebound_rom = eka2l1::loader::load_rom_from_pager(pager.get());
        REQUIRE(prebound_rom.has_value());
        const std::uint32_t loaded_after_dir = pager->chunks_loaded_count();
        const std::uint64_t comp_after_dir = pager->compressed_bytes_read();
        REQUIRE(loaded_after_dir > 0);
        std::vector<std::uint8_t> hdr_check(512);
        REQUIRE(mem.read(rom_base, hdr_check.data(), static_cast<std::uint32_t>(hdr_check.size())));
        REQUIRE(std::memcmp(hdr_check.data(), raw_rom.data(), 512) == 0);
        REQUIRE(pager->chunks_loaded_count() == loaded_after_dir);
        REQUIRE(pager->compressed_bytes_read() == comp_after_dir);

        std::vector<std::uint8_t> buf_check(9000);
        REQUIRE(mem.read(ff_ent->address_lin, buf_check.data(), static_cast<std::uint32_t>(buf_check.size())));
        REQUIRE(buf_check == ff_pad);
        REQUIRE(mem.read(zero_ent->address_lin, buf_check.data(), static_cast<std::uint32_t>(buf_check.size())));
        REQUIRE(buf_check == zero_pad);
        REQUIRE(mem.read(store_ent->address_lin, buf_check.data(), static_cast<std::uint32_t>(buf_check.size())));
        REQUIRE(buf_check == store_blob);
        // Second multi-chunk read hits the lock-free multi-chunk fast path with zero additional reads.
        const std::uint64_t comp_before_repeat = pager->compressed_bytes_read();
        REQUIRE(mem.read(store_ent->address_lin, buf_check.data(), static_cast<std::uint32_t>(buf_check.size())));
        REQUIRE(buf_check == store_blob);
        REQUIRE(pager->compressed_bytes_read() == comp_before_repeat);

        const auto raw_hot = io.get_raw_path(eka2l1::guest_path{u"Z:\\sys\\bin\\hot_span.bin"});
        REQUIRE(raw_hot.has_value());
        REQUIRE(eka2l1::common::file_size(*raw_hot) == hot_span.size());

        // Reboot simulation: clear_rom_pager + unbind + rebind must reload cleanly.
        ctrl->clear_rom_pager();
        pager->unbind_target();
        std::memset(rom_buf, 0, raw_rom.size());
        pager->bind_target(static_cast<std::uint8_t *>(rom_buf), raw_rom.size());
        ctrl->set_rom_pager(rom_base, static_cast<const std::uint8_t *>(rom_buf), raw_rom.size(),
            pager->chunk_shift(), pager->loaded_bits(), pager->chunk_count(), pager);
        REQUIRE(pager->chunks_loaded_count() == 0);
        std::vector<std::uint8_t> hot_after_reboot(hot_span.size());
        REQUIRE(mem.read(hot_ent->address_lin, hot_after_reboot.data(), static_cast<std::uint32_t>(hot_after_reboot.size())));
        REQUIRE(hot_after_reboot == hot_span);

        ctrl->clear_rom_pager();
        pager->unbind_target();
        eka2l1::common::unmap_memory(rom_buf, raw_rom.size());
    }

    // load_rom_file_to_memory fallback on EKA2ROM1 must reconstruct byte-identical ROM.
    void *full_buf = nullptr;
    std::size_t full_sz = 0;
    std::size_t full_cap = 0;
    REQUIRE(eka2l1::loader::load_rom_file_to_memory(eka2l1::host_path{ptr_path}, full_buf, full_sz, full_cap));
    REQUIRE(full_sz == raw_rom.size());
    REQUIRE(std::memcmp(full_buf, raw_rom.data(), full_sz) == 0);
    eka2l1::common::unmap_memory(full_buf, full_cap);

    // Corrupt EKA2ROM1 containers must be rejected cleanly.
    {
        auto bad_ver = seekable;
        bad_ver[8] = 99;
        const std::string p = eka2l1::add_path(root, "bad_ver.rom");
        std::ofstream f(p, std::ios::binary);
        f.write(reinterpret_cast<const char *>(bad_ver.data()), static_cast<std::streamsize>(bad_ver.size()));
        f.close();
        REQUIRE(eka2l1::loader::paged_rom::open(eka2l1::host_path{p}) == nullptr);
    }
    {
        auto trunc = seekable;
        trunc.resize(trunc.size() / 2);
        const std::string p = eka2l1::add_path(root, "trunc.rom");
        std::ofstream f(p, std::ios::binary);
        f.write(reinterpret_cast<const char *>(trunc.data()), static_cast<std::streamsize>(trunc.size()));
        f.close();
        REQUIRE(eka2l1::loader::paged_rom::open(eka2l1::host_path{p}) == nullptr);
    }
    {
        auto bad_payload = seekable;
        std::uint32_t ccount = 0;
        std::memcpy(&ccount, bad_payload.data() + 20, 4);
        std::uint32_t bad_ci = 0xFFFFFFFFU;
        for (std::uint32_t ci = 0; ci < ccount; ++ci) {
            std::uint64_t doff = 0;
            std::uint32_t csz = 0;
            std::uint32_t cflags = 0;
            std::memcpy(&doff, bad_payload.data() + 64 + ci * 16, 8);
            std::memcpy(&csz, bad_payload.data() + 64 + ci * 16 + 8, 4);
            std::memcpy(&cflags, bad_payload.data() + 64 + ci * 16 + 12, 4);
            if ((cflags & 3U) == 1U && csz > 8) {
                bad_payload[static_cast<std::size_t>(doff + csz / 2)] ^= 0xFFU;
                bad_ci = ci;
                break;
            }
        }
        REQUIRE(bad_ci != 0xFFFFFFFFU);
        const std::string p = eka2l1::add_path(root, "bad_deflate.rom");
        std::ofstream f(p, std::ios::binary);
        f.write(reinterpret_cast<const char *>(bad_payload.data()), static_cast<std::streamsize>(bad_payload.size()));
        f.close();
        auto bad_pager = eka2l1::loader::paged_rom::open(eka2l1::host_path{p});
        REQUIRE(bad_pager != nullptr);
        std::vector<std::uint8_t> tmp_buf(raw_rom.size());
        bad_pager->bind_target(tmp_buf.data(), tmp_buf.size());
        REQUIRE_FALSE(bad_pager->ensure_chunks(bad_ci, bad_ci));
        REQUIRE(bad_pager->chunks_loaded_count() == 0);
    }

    eka2l1::common::delete_folder(eka2l1::host_path{root});
}
