#!/usr/bin/env python3
"""Unit tests for scripts/repack_firmware.py."""

import gzip
import os
import struct
import sys
import tempfile
import unittest
import zipfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import repack_firmware as rf


def build_synthetic_rom(files: dict[str, bytes], rom_base: int = 0x80000000) -> bytes:
    """Build a minimal valid EKA2 Symbian ROM image with a nested directory tree."""
    tree: dict = {}
    for rel, payload in files.items():
        parts = rel.split("/")
        cur = tree
        for p in parts[:-1]:
            cur = cur.setdefault(p, {})
        cur[parts[-1]] = payload

    buf = bytearray(512)  # 512-byte ROM header placeholder
    file_addrs: dict[str, int] = {}

    def write_payloads(node: dict, prefix: str = "") -> None:
        for name, val in sorted(node.items()):
            rel = f"{prefix}/{name}" if prefix else name
            if isinstance(val, dict):
                write_payloads(val, rel)
            else:
                while len(buf) % 4:
                    buf.append(0)
                file_addrs[rel] = rom_base + len(buf)
                buf.extend(val)

    write_payloads(tree)

    def write_dir(node: dict, prefix: str = "") -> int:
        subdir_addrs: dict[str, int] = {}
        for name, val in sorted(node.items()):
            if isinstance(val, dict):
                rel = f"{prefix}/{name}" if prefix else name
                subdir_addrs[name] = write_dir(val, rel)

        while len(buf) % 4:
            buf.append(0)
        dir_off = len(buf)
        entries_blob = bytearray()
        for name, val in sorted(node.items()):
            rel = f"{prefix}/{name}" if prefix else name
            name_u16 = name.encode("utf-16le")
            if isinstance(val, dict):
                entries_blob.extend(struct.pack("<IIBB", 0, subdir_addrs[name], 0x10, len(name)))
            else:
                entries_blob.extend(struct.pack("<IIBB", len(val), file_addrs[rel], 0x01, len(name)))
            entries_blob.extend(name_u16)
            if (4 + len(entries_blob)) % 4 != 0:
                entries_blob.extend(b"\x00\x00")
        dir_size = 4 + len(entries_blob)
        buf.extend(struct.pack("<I", dir_size))
        buf.extend(entries_blob)
        return rom_base + dir_off

    root_dir_addr = write_dir(tree)
    while len(buf) % 4:
        buf.append(0)
    rdl_addr = rom_base + len(buf)
    buf.extend(struct.pack("<III", 1, 0, root_dir_addr))

    struct.pack_into("<III", buf, 140, rom_base, len(buf), rdl_addr)
    return bytes(buf)


def build_synthetic_rpkg(entries: list[tuple[str, bytes]]) -> bytes:
    out = bytearray()
    out.extend(struct.pack("<4I", ord("R"), ord("P"), ord("K"), ord("2")))
    out.extend(struct.pack("<BBHI", 1, 0, 0, len(entries)))
    out.extend(struct.pack("<II", 32, 0x2000DA5A))
    for path, data in entries:
        u16 = path.encode("utf-16le")
        out.extend(struct.pack("<QQQ", 0, 0, len(path)))
        out.extend(u16)
        out.extend(struct.pack("<Q", len(data)))
        out.extend(data)
    return bytes(out)


def build_sfnt_font(num_glyphs: int, num_hmetrics: int, index_to_loc_fmt: int, loca_len: int, hmtx_len: int) -> bytes:
    head = bytearray(54)
    struct.pack_into(">h", head, 50, index_to_loc_fmt)
    maxp = bytearray(6)
    struct.pack_into(">H", maxp, 4, num_glyphs)
    hhea = bytearray(36)
    struct.pack_into(">H", hhea, 34, num_hmetrics)
    tables = [
        (b"glyf", b"\x00" * 16),
        (b"head", bytes(head)),
        (b"hhea", bytes(hhea)),
        (b"hmtx", b"\x00" * hmtx_len),
        (b"loca", b"\x00" * loca_len),
        (b"maxp", bytes(maxp)),
    ]
    out = bytearray(struct.pack(">4sHHHH", b"\x00\x01\x00\x00", len(tables), 0, 0, 0))
    data_off = 12 + len(tables) * 16
    body = bytearray()
    for tag, payload in tables:
        out.extend(struct.pack(">4sIII", tag, 0, data_off + len(body), len(payload)))
        body.extend(payload)
    out.extend(body)
    return bytes(out)


def build_bytepair_e32img(code: bytes, rest: bytes) -> bytes:
    # Build an uncompressed BytePair stream (0 pairs per page) inside a valid V-format E32Image.
    def bp_section(payload: bytes) -> bytes:
        pages = [payload[i : i + 4096] for i in range(0, len(payload), 4096)] or [b""]
        encoded_pages = [b"\x00" + p for p in pages]
        header = struct.pack("<IIH", sum(len(x) for x in encoded_pages), len(payload), len(encoded_pages))
        sizes = b"".join(struct.pack("<H", len(x)) for x in encoded_pages)
        return header + sizes + b"".join(encoded_pages)

    code_offset = 160
    header = bytearray(code_offset)
    u1, u2, u3 = 0x10000079, 0x1000008D, 0x20001234
    check = rf._checked_uid_crc(u1, u2, u3)
    struct.pack_into("<IIII", header, 0, u1, u2, u3, check)
    header[16:20] = b"EPOC"
    struct.pack_into("<I", header, 28, rf.E32_COMPRESS_BYTEPAIR)
    struct.pack_into("<I", header, 44, 2 << 24)  # V-format header
    struct.pack_into("<I", header, 48, len(code))
    struct.pack_into("<I", header, 100, code_offset)
    struct.pack_into("<I", header, 124, len(code) + len(rest))
    struct.pack_into("<I", header, 128, 0x20009999)  # V-format secure_id (distinct from uid3)
    return bytes(header) + bp_section(code) + (bp_section(rest) if rest else b"")


class RepackFirmwareTest(unittest.TestCase):
    def test_dedup_fonts_locality_gzip_and_t2_prune(self) -> None:
        valid_ttf = build_sfnt_font(100, 50, 0, loca_len=202, hmtx_len=300)
        compact_ccc = build_sfnt_font(100, 50, 0, loca_len=100, hmtx_len=120)
        self.assertTrue(rf.has_truetype_glyph_tables(valid_ttf))
        self.assertFalse(rf.has_truetype_glyph_tables(compact_ccc))

        shared_dll = b"SHARED_ROM_DLL_" * 200
        override_dll = b"ROFS_OVERRIDE__" * 200
        hal_dll = b"HAL_DLL_BYTES__" * 20
        rom_bytes = build_synthetic_rom({
            "sys/bin/shared.dll": shared_dll,
            "sys/bin/override.dll": b"OLD_ROM_VER____" * 200,
            "sys/bin/Hal.dll": hal_dll,
        })
        rpkg_bytes = build_synthetic_rpkg([
            ("Z:\\data\\videos\\demo.mp4", b"OEM_VIDEO_" * 500),
            ("Z:\\System\\data\\sis\\NokiaEmail.sisx", b"OEM_SISX__" * 500),
            ("Z:\\resource\\apps\\Calendar_loc.r01", b"LOC_R01___" * 20),
            ("Z:\\resource\\apps\\Calendar.mif", b"BIG_ICON__" * 500),
            ("Z:\\sys\\bin\\shared.dll", shared_dll),
            ("Z:\\sys\\bin\\override.dll", override_dll),
            ("Z:\\sys\\bin\\Hal.dll", hal_dll),
            ("Z:\\resource\\Fonts\\S60SC.ccc", compact_ccc),
            ("Z:\\resource\\Fonts\\HeiseiGothS60.ttf", valid_ttf),
            ("Z:\\resource\\versions\\sw.txt", b"V 1.0\\nRM-409\\nNokia"),
            ("Z:\\private\\10202be9\\101f8765.cre", b"CRE_DATA" * 30),
            ("Z:\\system\\install\\NokiaStub.sis", b"STUB_SIS" * 20),
        ])

        with tempfile.TemporaryDirectory() as td:
            rom_p = os.path.join(td, "sym.rom")
            rpkg_p = os.path.join(td, "fw.rpkg")
            out_zip = os.path.join(td, "rofs.zip")
            out_rom = os.path.join(td, "sym.rom.gz")
            with open(rom_p, "wb") as f:
                f.write(rom_bytes)
            with open(rpkg_p, "wb") as f:
                f.write(rpkg_bytes)

            stats = rf.repack_firmware(
                rom_path=rom_p,
                rpkg_path=rpkg_p,
                out_rofs_path=out_zip,
                out_rom_path=out_rom,
                gzip_rom=True,
                prune_mode="none",
            )
            self.assertEqual(stats["droppedRomDuplicates"], 1)
            self.assertEqual(len(stats["droppedRejectedFonts"]), 1)
            self.assertEqual(stats["droppedRejectedFonts"][0]["path"], "resource/Fonts/S60SC.ccc")

            with zipfile.ZipFile(out_zip, "r") as zf:
                names = zf.namelist()
                self.assertNotIn("sys/bin/shared.dll", names)
                self.assertNotIn("resource/Fonts/S60SC.ccc", names)
                self.assertIn("resource/Fonts/HeiseiGothS60.ttf", names)
                self.assertIn("sys/bin/Hal.dll", names)
                self.assertIn("sys/bin/override.dll", names)
                self.assertIn("data/videos/demo.mp4", names)
                self.assertIn("System/data/sis/NokiaEmail.sisx", names)
                # Boot locality order:
                # Tier 0 metadata < Tier 1 cenrep/stub-sis < Tier 1 apps/*.r01 < Tier 2 fonts < Tier 3 apps/*.mif < Tier 4 sys/bin < Tier 6 cold OEM sisx/videos
                self.assertLess(names.index("resource/versions/sw.txt"), names.index("private/10202be9/101f8765.cre"))
                self.assertLess(names.index("private/10202be9/101f8765.cre"), names.index("system/install/NokiaStub.sis"))
                self.assertLess(names.index("system/install/NokiaStub.sis"), names.index("resource/apps/Calendar_loc.r01"))
                self.assertLess(names.index("resource/apps/Calendar_loc.r01"), names.index("resource/Fonts/HeiseiGothS60.ttf"))
                self.assertLess(names.index("resource/Fonts/HeiseiGothS60.ttf"), names.index("resource/apps/Calendar.mif"))
                self.assertLess(names.index("resource/apps/Calendar.mif"), names.index("sys/bin/override.dll"))
                self.assertLess(names.index("sys/bin/override.dll"), names.index("System/data/sis/NokiaEmail.sisx"))
                self.assertLess(names.index("sys/bin/override.dll"), names.index("data/videos/demo.mp4"))

            with open(out_rom, "rb") as f:
                gz_bytes = f.read()
            self.assertEqual(gz_bytes[:2], b"\x1f\x8b")
            self.assertEqual(gzip.decompress(gz_bytes), rom_bytes)

            # Verify --prune=safe drops OEM demo video & preinstalled sisx while preserving fonts and sys/bin
            out_zip_t2 = os.path.join(td, "rofs_t2.zip")
            stats_t2 = rf.repack_firmware(
                rom_path=out_rom,  # also verify gzipped input ROM works
                rpkg_path=out_zip,  # also verify ZIP input works
                out_rofs_path=out_zip_t2,
                prune_mode="safe",
            )
            self.assertEqual(stats_t2["prunedT2Entries"], 2)
            with zipfile.ZipFile(out_zip_t2, "r") as zf:
                self.assertNotIn("data/videos/demo.mp4", zf.namelist())
                self.assertNotIn("System/data/sis/NokiaEmail.sisx", zf.namelist())
                self.assertIn("resource/Fonts/HeiseiGothS60.ttf", zf.namelist())
                self.assertIn("sys/bin/override.dll", zf.namelist())

    def test_unwrap_bytepair_e32img(self) -> None:
        code = (b"\x00\x20\xa0\xe3\x1e\xff\x2f\xe1" * 600)
        rest = (b"\x01\x02\x03\x04" * 200)
        bp_img = build_bytepair_e32img(code, rest)
        unwrapped = rf.try_unwrap_bytepair_e32img(bp_img)
        self.assertIsNotNone(unwrapped)
        assert unwrapped is not None
        self.assertEqual(struct.unpack_from("<I", unwrapped, 28)[0], 0)
        self.assertEqual(unwrapped[160:], code + rest)
        self.assertEqual(
            rf.symbian_checked_uid_extra(unwrapped),
            struct.pack("<HHIIII", 0x5953, 16, 0x10000079, 0x1000008D, 0x20001234, 0x20009999),
        )
        non_e32_uid = struct.pack(
            "<IIII",
            0x101F4A6B,
            0x10003A3F,
            0x20005555,
            rf._checked_uid_crc(0x101F4A6B, 0x10003A3F, 0x20005555),
        ) + b"NOT_EPOC_RESOURCE"
        self.assertEqual(
            rf.symbian_checked_uid_extra(non_e32_uid),
            struct.pack("<HHIIII", 0x5953, 16, 0x101F4A6B, 0x10003A3F, 0x20005555, 0),
        )
        self.assertEqual(
            rf.symbian_checked_uid_extra(b"plain text without uid"),
            struct.pack("<HH", 0x5953, 0),
        )

    def test_seekable_rom_roundtrip_locality_and_metadata(self) -> None:
        # Build a ROM containing cold OEM files, core OS files, zero/0xFF fill, and random incompressible data.
        import zlib as _zlib

        u1, u2, u3 = 0x10000079, 0x1000008D, 0x100039CE
        euser_hdr = bytearray(160)
        struct.pack_into("<IIII", euser_hdr, 0, u1, u2, u3, rf._checked_uid_crc(u1, u2, u3))
        euser_hdr[16:20] = b"EPOC"
        struct.pack_into("<I", euser_hdr, 44, 2 << 24)
        struct.pack_into("<I", euser_hdr, 128, 0x1000ABCD)
        euser_body = bytes(euser_hdr) + (b"EUSER_CODE_" * 2000)

        # Incompressible pseudo-random bytes (>2 full 16 KiB chunks) to exercise STORE method
        incomp = bytearray(40000)
        x = 0x12345678
        for i in range(len(incomp)):
            x = (1664525 * x + 1013904223) & 0xFFFFFFFF
            incomp[i] = (x >> 24) & 0xFF

        rom_bytes = build_synthetic_rom({
            "sys/bin/cameraapp.exe": b"COLD_CAM___" * 4000,
            "sys/bin/zero_pad.dat": b"\x00" * 40000,
            "sys/bin/ff_pad.dat": b"\xff" * 40000,
            "sys/bin/random_oem.dat": bytes(incomp),
            "sys/bin/euser.dll": euser_body,
            "resource/charconv/utf8.rsc": b"CHARCONV_DATA" * 40,
        })

        seekable, sr = rf.encode_seekable_rom(rom_bytes, chunk_size=16384, level=6)
        self.assertEqual(seekable[:8], rf.SEEKABLE_ROM_MAGIC)
        self.assertEqual(rf.decode_seekable_rom(seekable), rom_bytes)
        self.assertGreaterEqual(sr["zeroChunks"], 1)
        self.assertGreaterEqual(sr["fillFfChunks"], 1)
        self.assertGreaterEqual(sr["storeChunks"], 1)
        self.assertGreaterEqual(sr["deflateChunks"], 1)

        # Inspect physical layout: Tier 0 (header/dir) < Tier 1 (euser) < Tier 3 (interior of cameraapp).
        layout = rf.parse_rom_layout(rom_bytes)
        euser_span = layout.files["sys/bin/euser.dll"]
        cam_span = layout.files["sys/bin/cameraapp.exe"]
        euser_chunk = (euser_span.offset + euser_span.size // 2) // 16384
        cam_chunk = (cam_span.offset + cam_span.size // 2) // 16384
        self.assertGreater(cam_chunk, 0)
        self.assertNotEqual(euser_chunk, cam_chunk)
        idx_off = struct.unpack_from("<I", seekable, 40)[0]
        ch0_off = struct.unpack_from("<QII", seekable, idx_off)[0]
        euser_off = struct.unpack_from("<QII", seekable, idx_off + euser_chunk * 16)[0]
        cam_off = struct.unpack_from("<QII", seekable, idx_off + cam_chunk * 16)[0]
        self.assertLess(ch0_off, euser_off)
        self.assertLess(euser_off, cam_off)

        # Verify metadata table includes euser.dll CheckedUid + E32Image SID.
        meta_off, meta_comp_sz, meta_raw_sz = struct.unpack_from("<III", seekable, 44)
        meta_raw = _zlib.decompress(seekable[meta_off : meta_off + meta_comp_sz], -_zlib.MAX_WBITS)
        self.assertEqual(len(meta_raw), meta_raw_sz)
        (entry_count,) = struct.unpack_from("<I", meta_raw, 0)
        self.assertEqual(entry_count, len(layout.files))
        by_addr = {}
        for i in range(entry_count):
            rec = struct.unpack_from("<IIIIII", meta_raw, 4 + i * 24)
            by_addr[rec[0]] = rec[1:]
        euser_meta = by_addr[layout.files["sys/bin/euser.dll"].addr_lin]
        self.assertEqual(euser_meta[:4], (u1, u2, u3, 0x1000ABCD))
        self.assertEqual(euser_meta[4], 7)  # valid_checked_uid | has_e32_sid | has_raw_uids

        # End-to-end repack_firmware(..., seekable_rom=True) + re-reading seekable ROM as input.
        rpkg_bytes = build_synthetic_rpkg([
            ("Z:\\resource\\versions\\sw.txt", b"V 1.0\\nRM-409\\nNokia"),
            ("Z:\\sys\\bin\\euser.dll", euser_body),
        ])
        with tempfile.TemporaryDirectory() as td:
            rom_p = os.path.join(td, "sym.rom")
            rpkg_p = os.path.join(td, "fw.rpkg")
            out_zip = os.path.join(td, "rofs.zip")
            out_rom = os.path.join(td, "sym.seekable.rom")
            out_zip2 = os.path.join(td, "rofs2.zip")
            with open(rom_p, "wb") as f:
                f.write(rom_bytes)
            with open(rpkg_p, "wb") as f:
                f.write(rpkg_bytes)

            stats = rf.repack_firmware(
                rom_path=rom_p,
                rpkg_path=rpkg_p,
                out_rofs_path=out_zip,
                out_rom_path=out_rom,
                seekable_rom=True,
                rom_chunk_size=16384,
            )
            self.assertEqual(stats["droppedRomDuplicates"], 1)
            self.assertEqual(stats["seekableRom"]["format"], "EKA2ROM1")
            self.assertEqual(rf.read_rom_bytes(out_rom), rom_bytes)

            # Re-repacking using the seekable ROM as input must deduplicate identically.
            stats2 = rf.repack_firmware(
                rom_path=out_rom,
                rpkg_path=rpkg_p,
                out_rofs_path=out_zip2,
            )
            self.assertEqual(stats2["droppedRomDuplicates"], 1)

    def test_trace_refined_generic_locality_tiers(self) -> None:
        # Plan B ROFS locality invariants: boot registries (including featreg 102744ca,
        # resource/cdl, system/data/wsini.ini), primary .r01, avkonfep/avkon2, fonts,
        # skins, *_aif.mif, compact .mif pack ahead of cold non-primary locales,
        # unused system/data, unused ROFS sys/bin, and cold media.
        entries = [
            rf.ArchiveEntry("data/videos/intro.mp4", "data/videos/intro.mp4", b"v" * 2048),
            rf.ArchiveEntry("system/data/random_cold.dat", "system/data/random_cold.dat", b"d" * 2048),
            rf.ArchiveEntry("sys/bin/unused_rofs_codec.dll", "sys/bin/unused_rofs_codec.dll", b"b" * 2048),
            rf.ArchiveEntry("resource/apps/huge_gallery.mif", "resource/apps/huge_gallery.mif", b"m" * 300000),
            rf.ArchiveEntry("resource/avkon.r93", "resource/avkon.r93", b"r" * 1024),
            rf.ArchiveEntry("resource/apps/menu.mif", "resource/apps/menu.mif", b"i" * 20000),
            rf.ArchiveEntry("resource/apps/calendar_aif.mif", "resource/apps/calendar_aif.mif", b"a" * 2000),
            rf.ArchiveEntry("resource/skins/101f84b9/series60skin.mif", "resource/skins/101f84b9/series60skin.mif", b"s" * 40000),
            rf.ArchiveEntry("resource/fonts/S60SNR.ttf", "resource/fonts/s60snr.ttf", b"f" * 50000),
            rf.ArchiveEntry("resource/apps/avkon2.mif", "resource/apps/avkon2.mif", b"k" * 10000),
            rf.ArchiveEntry("sys/bin/avkonfep.dll", "sys/bin/avkonfep.dll", b"p" * 10000),
            rf.ArchiveEntry("resource/avkon.r01", "resource/avkon.r01", b"e" * 1024),
            rf.ArchiveEntry("system/data/wsini.ini", "system/data/wsini.ini", b"w" * 512),
            rf.ArchiveEntry("resource/cdl/10281fc6_cdl_detail.rsc", "resource/cdl/10281fc6_cdl_detail.rsc", b"c" * 64),
            rf.ArchiveEntry("private/102744ca/featreg.cfg", "private/102744ca/featreg.cfg", b"g" * 32),
            rf.ArchiveEntry("resource/versions/sw.txt", "resource/versions/sw.txt", b"sw"),
        ]
        ordered = [e.rel_lower for e in sorted(entries, key=rf.boot_locality_sort_key)]
        self.assertLess(ordered.index("resource/versions/sw.txt"), ordered.index("private/102744ca/featreg.cfg"))
        self.assertLess(ordered.index("private/102744ca/featreg.cfg"), ordered.index("resource/avkon.r01"))
        self.assertLess(ordered.index("resource/cdl/10281fc6_cdl_detail.rsc"), ordered.index("resource/avkon.r01"))
        self.assertLess(ordered.index("system/data/wsini.ini"), ordered.index("resource/avkon.r01"))
        self.assertLess(ordered.index("resource/avkon.r01"), ordered.index("sys/bin/avkonfep.dll"))
        self.assertLess(ordered.index("resource/apps/avkon2.mif"), ordered.index("resource/fonts/s60snr.ttf"))
        self.assertLess(ordered.index("resource/fonts/s60snr.ttf"), ordered.index("resource/skins/101f84b9/series60skin.mif"))
        self.assertLess(ordered.index("resource/skins/101f84b9/series60skin.mif"), ordered.index("resource/apps/calendar_aif.mif"))
        self.assertLess(ordered.index("resource/apps/calendar_aif.mif"), ordered.index("resource/apps/menu.mif"))
        self.assertLess(ordered.index("resource/apps/menu.mif"), ordered.index("resource/avkon.r93"))
        self.assertLess(ordered.index("resource/avkon.r93"), ordered.index("resource/apps/huge_gallery.mif"))
        self.assertLess(ordered.index("resource/apps/huge_gallery.mif"), ordered.index("sys/bin/unused_rofs_codec.dll"))
        self.assertLess(ordered.index("sys/bin/unused_rofs_codec.dll"), ordered.index("system/data/random_cold.dat"))
        self.assertLess(ordered.index("system/data/random_cold.dat"), ordered.index("data/videos/intro.mp4"))

        # Plan A ROM locality invariants + rom_exception_search_tab in Tier 0.
        self.assertEqual(rf.rom_entry_locality_tier("sys/bin/egul.dll", 20000), 1)
        self.assertEqual(rf.rom_entry_locality_tier("sys/bin/svgengine.dll", 500000), 1)
        self.assertEqual(rf.rom_entry_locality_tier("sys/bin/101fe2aa.dll", 120000), 1)
        self.assertEqual(rf.rom_entry_locality_tier("sys/bin/10281fc6.dll", 700000), 2)
        self.assertEqual(rf.rom_entry_locality_tier("sys/bin/ekern.exe", 220000), 2)
        self.assertEqual(rf.rom_entry_locality_tier("sys/bin/cameraapp.exe", 80000), 4)

        # Verify rom_exception_search_tab chunk is pulled into Tier 0 even if not inside layout.files.
        rom_bytes = bytearray(build_synthetic_rom({
            "sys/bin/cameraapp.exe": b"COLD_CAM___" * 4000,
            "sys/bin/euser.dll": b"EUSER_CODE_" * 2000,
        }))
        # Append an exception search table at the tail and wire rom_header offset 188 -> exc_tab_addr.
        while len(rom_bytes) < 65536:
            rom_bytes.append(0xAA)
        exc_off = len(rom_bytes)
        rom_bytes.extend(struct.pack("<IIIII", 4, 0x80001000, 0x80002000, 0x80003000, 0x80004000))
        struct.pack_into("<I", rom_bytes, 188, 0x80000000 + exc_off)
        seekable, _ = rf.encode_seekable_rom(bytes(rom_bytes), chunk_size=16384, level=6)
        exc_chunk = exc_off // 16384
        idx_off = struct.unpack_from("<I", seekable, 40)[0]
        exc_data_off = struct.unpack_from("<QII", seekable, idx_off + exc_chunk * 16)[0]
        layout = rf.parse_rom_layout(bytes(rom_bytes))
        euser_span = layout.files["sys/bin/euser.dll"]
        euser_chunk = (euser_span.offset + euser_span.size // 2) // 16384
        euser_data_off = struct.unpack_from("<QII", seekable, idx_off + euser_chunk * 16)[0]
        self.assertLess(exc_data_off, euser_data_off)

    def test_eka1_header_and_zero_byte_meta_alias_safety(self) -> None:
        import zlib as _zlib
        # 1. EKA1 (rom_base == 0x50000000): offset 188 is display size_y, never an exception table.
        eka1_rom = bytearray(build_synthetic_rom({
            "sys/bin/euser.dll": b"EKA1_EUSER_" * 1500,
        }))
        # Patch rom_base from 0x80000000 to 0x50000000 and adjust header/dir pointers accordingly.
        old_base = 0x80000000
        new_base = 0x50000000
        delta = new_base - old_base
        struct.pack_into("<I", eka1_rom, 140, new_base)
        rdl_addr = struct.unpack_from("<I", eka1_rom, 148)[0] + delta
        struct.pack_into("<I", eka1_rom, 148, rdl_addr)
        rdl_off = rdl_addr - new_base
        (num_roots,) = struct.unpack_from("<I", eka1_rom, rdl_off)
        visited: set[int] = set()
        def rebase_dir(doff: int) -> None:
            if doff in visited or doff < 0 or doff + 4 > len(eka1_rom):
                return
            visited.add(doff)
            (dsize,) = struct.unpack_from("<I", eka1_rom, doff)
            pos = doff + 4
            end = min(len(eka1_rom), doff + dsize)
            while pos < end and pos + 10 <= len(eka1_rom):
                esz, eaddr, attrib, nlen = struct.unpack_from("<IIBB", eka1_rom, pos)
                struct.pack_into("<I", eka1_rom, pos + 4, eaddr + delta)
                pos += 10 + nlen * 2
                if pos % 4 != 0:
                    pos += 2
                if attrib & 0x10:
                    rebase_dir((eaddr + delta) - new_base)
        for i in range(num_roots):
            off = rdl_off + 4 + i * 8
            hw, daddr = struct.unpack_from("<II", eka1_rom, off)
            struct.pack_into("<II", eka1_rom, off, hw, daddr + delta)
            rebase_dir((daddr + delta) - new_base)

        # Put a value at offset 188 that would have landed inside ROM if offset 188 were parsed on EKA1.
        fake_exc_off = 4096
        struct.pack_into("<I", eka1_rom, fake_exc_off, 16)
        struct.pack_into("<I", eka1_rom, 188, new_base + fake_exc_off)
        eka1_layout = rf.parse_rom_layout(bytes(eka1_rom))
        self.assertFalse(any(start == fake_exc_off for start, _ in eka1_layout.dir_spans))

        # 2. A 0-byte ROM entry sharing addr_lin with a non-empty CheckedUid entry must never clobber it.
        u1, u2, u3 = 0x10000079, 0x1000008D, 0x20003333
        body = bytearray(256)
        struct.pack_into("<IIII", body, 0, u1, u2, u3, rf._checked_uid_crc(u1, u2, u3))
        shared_addr = 0x80002000
        layout = rf.RomLayout(
            rom_base=0x80000000,
            rom_size=65536,
            dir_spans=[(0, 512)],
            files={
                "sys/bin/empty_marker.dat": rf.RomFileSpan("sys/bin/empty_marker.dat", "sys/bin/empty_marker.dat", shared_addr, 0x2000, 0, b""),
                "sys/bin/real_app.dll": rf.RomFileSpan("sys/bin/real_app.dll", "sys/bin/real_app.dll", shared_addr, 0x2000, len(body), bytes(body)),
            },
        )
        meta_comp, meta_raw_sz, meta_cnt = rf.build_rom_entry_meta_table(layout)
        self.assertEqual(meta_cnt, 1)
        meta_raw = _zlib.decompress(meta_comp, -_zlib.MAX_WBITS)
        self.assertEqual(len(meta_raw), meta_raw_sz)
        rec = struct.unpack_from("<IIIIII", meta_raw, 4)
        self.assertEqual(rec[:4], (shared_addr, u1, u2, u3))
        self.assertEqual(rec[5] & 1, 1)


if __name__ == "__main__":
    unittest.main()
