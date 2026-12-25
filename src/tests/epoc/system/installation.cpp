#include <catch2/catch.hpp>

#include <common/buffer.h>
#include <common/cvt.h>
#include <common/fileutils.h>
#include <common/path.h>
#include <common/platform.h>
#include <common/virtualmem.h>
#include <config/config.h>
#include <loader/rom.h>
#include <system/devices.h>
#include <system/installation/archive.h>
#include <system/installation/rpkg.h>
#include <vfs/vfs.h>

#include <zlib.h>

#include <cstring>
#include <fstream>
#include <vector>

#if !EKA2L1_PLATFORM(WIN32)
#include <sys/stat.h>
#endif

using namespace eka2l1;

namespace {
    struct firmware_fixture {
        const std::string root = "firmware_case_test/";
        config::state conf;

        firmware_fixture() {
            common::delete_folder(eka2l1::host_path{root});
            common::create_directories(eka2l1::host_path{root});
            conf.storage = eka2l1::host_path{root};
        }

        ~firmware_fixture() {
            common::delete_folder(eka2l1::host_path{root});
        }

        void check_installed(device_manager &devices) {
            REQUIRE(devices.total() == 1);
            REQUIRE(devices.get("CASE-1")->ver == epocver::epoc91);

            io_system io;
            auto fs = create_physical_filesystem(epocver::epoc91, "");
            io.add_filesystem(fs);
            REQUIRE(io.mount_physical_path(drive_a, drive_media::physical, io_attrib_internal,
                eka2l1::host_path{add_path(root, "drives/z/case-1/")}));
            auto dir = io.open_dir(eka2l1::guest_path{u"A:\\private\\12345678\\*.MID"}, {}, io_attrib_include_file);
            REQUIRE(dir);
            const auto entry = dir->get_next_entry();
            REQUIRE(entry);
            REQUIRE(entry->name.utf16() == u"Intro_Groove 01.mid");
            REQUIRE_FALSE(dir->get_next_entry());
            REQUIRE(io.open_file(eka2l1::guest_path{u"A:\\PRIVATE\\12345678\\intro_groove 01.MID"}, READ_MODE));
        }
    };
}

TEST_CASE("rpkg_installation_preserves_firmware_names", "[installation]") {
    firmware_fixture fixture;
    const std::string path = add_path(fixture.root, "case.rpkg");
    {
        std::ofstream file(path, std::ios::binary);
        auto write = [&](auto value) {
            file.write(reinterpret_cast<const char *>(&value), sizeof(value));
        };
        for (const std::uint32_t magic : { 'R', 'P', 'K', '2' }) {
            write(magic);
        }
        write(std::uint8_t(9));
        write(std::uint8_t(1));
        write(std::uint16_t(0));
        write(std::uint32_t(3));
        write(std::uint32_t(32));
        write(std::uint32_t(0));
        auto entry = [&](const std::u16string &name, const std::string &data) {
            write(std::uint64_t(0));
            write(std::uint64_t(0));
            write(std::uint64_t(name.size()));
            file.write(reinterpret_cast<const char *>(name.data()), name.size() * sizeof(char16_t));
            write(std::uint64_t(data.size()));
            file.write(data.data(), data.size());
        };
        entry(u"Z:\\Resource\\Versions\\Platform.txt", "SymbianOSMajorVersion=9\nSymbianOSMinorVersion=1\n");
        entry(u"Z:\\resource\\versions\\Product.txt", "Manufacturer=Test\nProduct=CASE-1\nModel=Case fixture\n");
        entry(u"Z:\\Private\\12345678\\Intro_Groove 01.mid", "sample");
    }
    device_manager devices(&fixture.conf);
    std::string code;
    REQUIRE(loader::install_rpkg(&devices, eka2l1::host_path{path}, eka2l1::host_path{add_path(fixture.root, "drives/z/")}, code,
        false, nullptr, nullptr) == device_installation_none);
    REQUIRE(code == "case-1");
    fixture.check_installed(devices);
}

TEST_CASE("archive_installation_preserves_firmware_names", "[installation]") {
    firmware_fixture fixture;
    device_manager devices(&fixture.conf);
    REQUIRE(loader::install_archive(&devices, eka2l1::host_path{"systemassets/case_device.zip"},
        eka2l1::host_path{add_path(fixture.root, "roms/")}, eka2l1::host_path{add_path(fixture.root, "drives/z/")}, false,
        nullptr, nullptr) == device_installation_none);
    fixture.check_installed(devices);
}

TEST_CASE("archive_firmware_variants_need_their_files", "[installation]") {
    const eka2l1::host_path archive{"systemassets/firmware_variants.zip"};

    std::vector<std::string> variants;
    REQUIRE(loader::list_archive_firmware_variants(archive, variants) == device_installation_none);
    REQUIRE(variants == std::vector<std::string>{ "Region A (0000001)", "Region B (0000002)" });

    firmware_fixture fixture;
    device_manager devices(&fixture.conf);
    std::vector<std::string> offered;
    REQUIRE(loader::install_archive(&devices, archive, eka2l1::host_path{add_path(fixture.root, "roms/")},
                eka2l1::host_path{add_path(fixture.root, "drives/z/")}, false, nullptr, nullptr,
                [&offered](const std::vector<std::string> &list) {
                    offered = list;
                    return 1;
                })
        == device_installation_fpsx_corrupt);
    REQUIRE(offered == variants);
    REQUIRE(devices.total() == 0);
    REQUIRE(!common::exists(eka2l1::host_path{add_path(fixture.root, "roms/tempfirmware/")}));
}

TEST_CASE("pkzip_rofs_and_gzip_rom_in_place_pointer_installation", "[installation]") {
    auto append_u16 = [](std::vector<std::uint8_t> &out, const std::uint16_t v) {
        out.push_back(static_cast<std::uint8_t>(v & 0xFF));
        out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFF));
    };
    auto append_u32 = [](std::vector<std::uint8_t> &out, const std::uint32_t v) {
        out.push_back(static_cast<std::uint8_t>(v & 0xFF));
        out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFF));
        out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFF));
        out.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFF));
    };
    auto deflate_bytes = [](const std::string &src, const int window_bits) {
        z_stream zs{};
        REQUIRE(deflateInit2(&zs, 6, Z_DEFLATED, window_bits, 8, Z_DEFAULT_STRATEGY) == Z_OK);
        std::vector<std::uint8_t> dst(deflateBound(&zs, static_cast<uLong>(src.size())) + 64);
        zs.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(src.data()));
        zs.avail_in = static_cast<uInt>(src.size());
        zs.next_out = dst.data();
        zs.avail_out = static_cast<uInt>(dst.size());
        REQUIRE(deflate(&zs, Z_FINISH) == Z_STREAM_END);
        dst.resize(zs.total_out);
        deflateEnd(&zs);
        return dst;
    };

    firmware_fixture fixture;
    const std::string readonly_dir = add_path(fixture.root, "readonly_src/");
    common::create_directories(eka2l1::host_path{readonly_dir});

    // Build a minimal PKZIP ROFS archive with DEFLATE entries
    const std::vector<std::pair<std::string, std::string>> entries = {
        { "Resource/Versions/Platform.txt", "SymbianOSMajorVersion=9\nSymbianOSMinorVersion=1\n" },
        { "resource/versions/Product.txt", "Manufacturer=Test\nProduct=CASE-1\nModel=Case fixture\n" },
        { "Private/12345678/Intro_Groove 01.mid", "sample-midi-payload" },
    };
    std::vector<std::uint8_t> zip_out;
    std::vector<std::uint8_t> cd;
    for (const auto &[name, data] : entries) {
        const std::uint32_t local_off = static_cast<std::uint32_t>(zip_out.size());
        const auto payload = deflate_bytes(data, -MAX_WBITS);
        const std::uint32_t crc = static_cast<std::uint32_t>(
            ::crc32(0L, reinterpret_cast<const Bytef *>(data.data()), static_cast<uInt>(data.size())));

        append_u32(zip_out, 0x04034B50U);
        append_u16(zip_out, 20);
        append_u16(zip_out, 0);
        append_u16(zip_out, 8);
        append_u16(zip_out, 0);
        append_u16(zip_out, 0x3821);
        append_u32(zip_out, crc);
        append_u32(zip_out, static_cast<std::uint32_t>(payload.size()));
        append_u32(zip_out, static_cast<std::uint32_t>(data.size()));
        append_u16(zip_out, static_cast<std::uint16_t>(name.size()));
        append_u16(zip_out, 0);
        zip_out.insert(zip_out.end(), name.begin(), name.end());
        zip_out.insert(zip_out.end(), payload.begin(), payload.end());

        append_u32(cd, 0x02014B50U);
        append_u16(cd, 20);
        append_u16(cd, 20);
        append_u16(cd, 0);
        append_u16(cd, 8);
        append_u16(cd, 0);
        append_u16(cd, 0x3821);
        append_u32(cd, crc);
        append_u32(cd, static_cast<std::uint32_t>(payload.size()));
        append_u32(cd, static_cast<std::uint32_t>(data.size()));
        append_u16(cd, static_cast<std::uint16_t>(name.size()));
        append_u16(cd, 0);
        append_u16(cd, 0);
        append_u16(cd, 0);
        append_u16(cd, 0);
        append_u32(cd, 0);
        append_u32(cd, local_off);
        cd.insert(cd.end(), name.begin(), name.end());
    }
    const std::uint32_t cd_off = static_cast<std::uint32_t>(zip_out.size());
    zip_out.insert(zip_out.end(), cd.begin(), cd.end());
    append_u32(zip_out, 0x06054B50U);
    append_u16(zip_out, 0);
    append_u16(zip_out, 0);
    append_u16(zip_out, static_cast<std::uint16_t>(entries.size()));
    append_u16(zip_out, static_cast<std::uint16_t>(entries.size()));
    append_u32(zip_out, static_cast<std::uint32_t>(cd.size()));
    append_u32(zip_out, cd_off);
    append_u16(zip_out, 0);

    // Build a minimal synthetic EKA2 ROM and gzip it
    std::string raw_rom(512, '\0');
    const std::uint32_t rom_base = 0x80000000U;
    const std::uint32_t dir_off = 512;
    const std::uint32_t rdl_off = 516;
    raw_rom.resize(528, '\0');
    const std::uint32_t rom_size = static_cast<std::uint32_t>(raw_rom.size());
    const std::uint32_t rdl_addr = rom_base + rdl_off;
    const std::uint32_t dir_addr = rom_base + dir_off;
    const std::uint32_t dir_size = 4;
    const std::uint32_t rdl_count = 1;
    std::memcpy(raw_rom.data() + 140, &rom_base, 4);
    std::memcpy(raw_rom.data() + 144, &rom_size, 4);
    std::memcpy(raw_rom.data() + 148, &rdl_addr, 4);
    std::memcpy(raw_rom.data() + dir_off, &dir_size, 4);
    std::memcpy(raw_rom.data() + rdl_off, &rdl_count, 4);
    std::memcpy(raw_rom.data() + rdl_off + 8, &dir_addr, 4);
    const auto gz_rom = deflate_bytes(raw_rom, 16 + MAX_WBITS);

    const std::string zip_path = add_path(readonly_dir, "symbian.zip");
    const std::string rom_path = add_path(readonly_dir, "symbian.rom");
    {
        std::ofstream zf(zip_path, std::ios::binary);
        zf.write(reinterpret_cast<const char *>(zip_out.data()), static_cast<std::streamsize>(zip_out.size()));
    }
    {
        std::ofstream rf(rom_path, std::ios::binary);
        rf.write(reinterpret_cast<const char *>(gz_rom.data()), static_cast<std::streamsize>(gz_rom.size()));
    }
#if !EKA2L1_PLATFORM(WIN32)
    ::chmod(zip_path.c_str(), 0444);
    ::chmod(rom_path.c_str(), 0444);
#endif

    device_manager devices(&fixture.conf);
    REQUIRE(loader::install_rom_with_optional_rpkg(&devices, eka2l1::host_path{rom_path}, eka2l1::host_path{zip_path},
        eka2l1::host_path{add_path(fixture.root, "roms/")}, eka2l1::host_path{add_path(fixture.root, "drives/z/")},
        false, nullptr, nullptr, true) == device_installation_none);

    REQUIRE(devices.total() == 1);
    REQUIRE(devices.get("CASE-1") != nullptr);
    REQUIRE(devices.get("CASE-1")->ver == epocver::epoc91);

    // Read-only inputs must record `.path` pointers rather than copying payloads into drives/z or roms/
#if !EKA2L1_PLATFORM(WIN32)
    REQUIRE(common::exists(eka2l1::host_path{add_path(fixture.root, "drives/z/case-1.rpkg.path")}));
    REQUIRE_FALSE(common::exists(eka2l1::host_path{add_path(fixture.root, "drives/z/case-1.rpkg")}));
    REQUIRE(common::exists(eka2l1::host_path{add_path(fixture.root, "roms/case-1/SYM.ROM.path")}));
    REQUIRE_FALSE(common::exists(eka2l1::host_path{add_path(fixture.root, "roms/case-1/SYM.ROM")}));
#endif
    // Non-metadata ROFS entries must NOT be extracted eagerly during in-place install
    REQUIRE_FALSE(common::exists(eka2l1::host_path{add_path(fixture.root, "drives/z/case-1/Private/12345678/Intro_Groove 01.mid")}));
    REQUIRE(common::exists(eka2l1::host_path{add_path(fixture.root, "drives/z/case-1/Resource/Versions/Platform.txt")}));

    // Verify ROM loader transparently follows SYM.ROM.path + gunzips it
    void *rom_buf = nullptr;
    std::size_t rom_len = 0;
    std::size_t rom_cap = 0;
    REQUIRE(loader::load_rom_file_to_memory(eka2l1::host_path{add_path(fixture.root, "roms/case-1/SYM.ROM")},
        rom_buf, rom_len, rom_cap));
    REQUIRE(rom_len == raw_rom.size());
    REQUIRE(std::memcmp(rom_buf, raw_rom.data(), rom_len) == 0);
    common::ro_buf_stream rom_stream(static_cast<std::uint8_t *>(rom_buf), rom_len);
    auto parsed_rom = loader::load_rom(&rom_stream);
    REQUIRE(parsed_rom.has_value());

    // Verify rom_file_system mounts the read-only PKZIP via `.rpkg.path` and inflates the MIDI entry
    io_system io;
    auto rom_fs = create_rom_filesystem(&(*parsed_rom), nullptr, epocver::epoc91, "CASE-1");
    io.add_filesystem(rom_fs);
    REQUIRE(io.mount_physical_path(drive_z, drive_media::rom, io_attrib_internal | io_attrib_write_protected,
        eka2l1::host_path{add_path(fixture.root, "drives/z/")}));
    auto midi = io.open_file(eka2l1::guest_path{u"Z:\\PRIVATE\\12345678\\intro_groove 01.MID"}, READ_MODE | BIN_MODE);
    REQUIRE(midi != nullptr);
    std::string payload(static_cast<std::size_t>(midi->size()), '\0');
    REQUIRE(midi->read_file(payload.data(), 1, static_cast<std::uint32_t>(payload.size())) == 19);
    REQUIRE(payload == "sample-midi-payload");

    common::unmap_memory(rom_buf, rom_cap);
#if !EKA2L1_PLATFORM(WIN32)
    ::chmod(zip_path.c_str(), 0644);
    ::chmod(rom_path.c_str(), 0644);
#endif
}

TEST_CASE("seekable_rom_and_pkzip_rofs_in_place_installation", "[installation]") {
    firmware_fixture fixture;
    const std::string readonly_dir = add_path(fixture.root, "readonly_src/");
    common::create_directories(eka2l1::host_path{readonly_dir});

    auto append_u16 = [](std::vector<std::uint8_t> &buf, const std::uint16_t v) {
        buf.push_back(static_cast<std::uint8_t>(v & 0xFF));
        buf.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFF));
    };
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
    auto deflate_bytes = [](const std::string &in, const int window_bits) {
        std::vector<std::uint8_t> out(compressBound(static_cast<uLong>(in.size())) + 64);
        z_stream zs{};
        REQUIRE(deflateInit2(&zs, 6, Z_DEFLATED, window_bits, 8, Z_DEFAULT_STRATEGY) == Z_OK);
        zs.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(in.data()));
        zs.avail_in = static_cast<uInt>(in.size());
        zs.next_out = out.data();
        zs.avail_out = static_cast<uInt>(out.size());
        REQUIRE(deflate(&zs, Z_FINISH) == Z_STREAM_END);
        out.resize(static_cast<std::size_t>(zs.total_out));
        deflateEnd(&zs);
        return out;
    };

    const std::vector<std::pair<std::string, std::string>> entries = {
        { "Resource/Versions/Platform.txt", "SymbianOSMajorVersion=9\nSymbianOSMinorVersion=4\n" },
        { "resource/versions/Product.txt", "Manufacturer=Test\nProduct=CASE-2\nModel=Seekable ROM fixture\n" },
    };
    std::vector<std::uint8_t> zip_out;
    std::vector<std::uint8_t> cd;
    for (const auto &[name, data] : entries) {
        const std::uint32_t local_off = static_cast<std::uint32_t>(zip_out.size());
        const auto payload = deflate_bytes(data, -MAX_WBITS);
        const std::uint32_t crc = static_cast<std::uint32_t>(
            ::crc32(0L, reinterpret_cast<const Bytef *>(data.data()), static_cast<uInt>(data.size())));
        append_u32(zip_out, 0x04034B50U);
        append_u16(zip_out, 20);
        append_u16(zip_out, 0);
        append_u16(zip_out, 8);
        append_u16(zip_out, 0);
        append_u16(zip_out, 0x3821);
        append_u32(zip_out, crc);
        append_u32(zip_out, static_cast<std::uint32_t>(payload.size()));
        append_u32(zip_out, static_cast<std::uint32_t>(data.size()));
        append_u16(zip_out, static_cast<std::uint16_t>(name.size()));
        append_u16(zip_out, 0);
        zip_out.insert(zip_out.end(), name.begin(), name.end());
        zip_out.insert(zip_out.end(), payload.begin(), payload.end());

        append_u32(cd, 0x02014B50U);
        append_u16(cd, 20);
        append_u16(cd, 20);
        append_u16(cd, 0);
        append_u16(cd, 8);
        append_u16(cd, 0);
        append_u16(cd, 0x3821);
        append_u32(cd, crc);
        append_u32(cd, static_cast<std::uint32_t>(payload.size()));
        append_u32(cd, static_cast<std::uint32_t>(data.size()));
        append_u16(cd, static_cast<std::uint16_t>(name.size()));
        append_u16(cd, 0);
        append_u16(cd, 0);
        append_u16(cd, 0);
        append_u16(cd, 0);
        append_u32(cd, 0);
        append_u32(cd, local_off);
        cd.insert(cd.end(), name.begin(), name.end());
    }
    const std::uint32_t cd_off = static_cast<std::uint32_t>(zip_out.size());
    zip_out.insert(zip_out.end(), cd.begin(), cd.end());
    append_u32(zip_out, 0x06054B50U);
    append_u16(zip_out, 0);
    append_u16(zip_out, 0);
    append_u16(zip_out, static_cast<std::uint16_t>(entries.size()));
    append_u16(zip_out, static_cast<std::uint16_t>(entries.size()));
    append_u32(zip_out, static_cast<std::uint32_t>(cd.size()));
    append_u32(zip_out, cd_off);
    append_u16(zip_out, 0);

    // Build minimal EKA2 ROM and wrap in EKA2ROM1 container
    std::string raw_rom(528, '\0');
    const std::uint32_t rom_base = 0x80000000U;
    const std::uint32_t dir_off = 512;
    const std::uint32_t rdl_off = 516;
    const std::uint32_t rom_size = static_cast<std::uint32_t>(raw_rom.size());
    const std::uint32_t rdl_addr = rom_base + rdl_off;
    const std::uint32_t dir_addr = rom_base + dir_off;
    const std::uint32_t dir_size = 4;
    const std::uint32_t rdl_count = 1;
    std::memcpy(raw_rom.data() + 140, &rom_base, 4);
    std::memcpy(raw_rom.data() + 144, &rom_size, 4);
    std::memcpy(raw_rom.data() + 148, &rdl_addr, 4);
    std::memcpy(raw_rom.data() + dir_off, &dir_size, 4);
    std::memcpy(raw_rom.data() + rdl_off, &rdl_count, 4);
    std::memcpy(raw_rom.data() + rdl_off + 8, &dir_addr, 4);

    const auto chunk_comp = deflate_bytes(raw_rom, -MAX_WBITS);
    std::vector<std::uint8_t> seek_rom;
    seek_rom.insert(seek_rom.end(), loader::SEEKABLE_ROM_MAGIC, loader::SEEKABLE_ROM_MAGIC + 8);
    append_u32(seek_rom, loader::SEEKABLE_ROM_VERSION);
    append_u32(seek_rom, 0);
    append_u32(seek_rom, 4096);
    append_u32(seek_rom, 1);
    append_u64(seek_rom, raw_rom.size());
    append_u32(seek_rom, rom_base);
    append_u32(seek_rom, rom_size);
    append_u32(seek_rom, 64);
    append_u32(seek_rom, 0);
    append_u32(seek_rom, 0);
    append_u32(seek_rom, 0);
    append_u32(seek_rom, 0);
    append_u32(seek_rom, 0);
    append_u64(seek_rom, 80);
    append_u32(seek_rom, static_cast<std::uint32_t>(chunk_comp.size()));
    append_u32(seek_rom, 1);
    seek_rom.insert(seek_rom.end(), chunk_comp.begin(), chunk_comp.end());

    const std::string zip_path = add_path(readonly_dir, "symbian.zip");
    const std::string rom_path = add_path(readonly_dir, "symbian.rom");
    {
        std::ofstream zf(zip_path, std::ios::binary);
        zf.write(reinterpret_cast<const char *>(zip_out.data()), static_cast<std::streamsize>(zip_out.size()));
    }
    {
        std::ofstream rf(rom_path, std::ios::binary);
        rf.write(reinterpret_cast<const char *>(seek_rom.data()), static_cast<std::streamsize>(seek_rom.size()));
    }

    REQUIRE(loader::is_seekable_rom_file(eka2l1::host_path{rom_path}));
    REQUIRE(loader::should_install_requires_additional_rpkg(eka2l1::host_path{rom_path}));

    device_manager devices(&fixture.conf);
    REQUIRE(loader::install_rom_with_optional_rpkg(&devices, eka2l1::host_path{rom_path}, eka2l1::host_path{zip_path},
        eka2l1::host_path{add_path(fixture.root, "roms/")}, eka2l1::host_path{add_path(fixture.root, "drives/z/")},
        false, nullptr, nullptr, true) == device_installation_none);

    REQUIRE(devices.total() == 1);
    REQUIRE(devices.get("CASE-2") != nullptr);
    REQUIRE(devices.get("CASE-2")->ver == epocver::epoc94);

    const host_path installed_rom{ add_path(fixture.root, "roms/case-2/SYM.ROM") };
    REQUIRE(loader::is_seekable_rom_file(installed_rom));
    auto pager = loader::paged_rom::open(installed_rom);
    REQUIRE(pager != nullptr);
    auto parsed = loader::load_rom_from_pager(pager.get());
    REQUIRE(parsed.has_value());
    REQUIRE(parsed->header.rom_base == rom_base);
}
