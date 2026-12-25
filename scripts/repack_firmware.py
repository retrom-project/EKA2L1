#!/usr/bin/env python3
"""Offline Symbian firmware repacker for EKA2L1 / Retrom.

Repacks a (SYM.ROM, orig.rpkg|rofs.zip) pair into:
  1. A lossless deduplicated, boot-locality-sorted DEFLATE-6 ROFS ZIP
     (removing byte-identical SYM.ROM duplicates and SFNT-invalid compact
     .ccc fonts rejected by EKA2L1's FreeType adapter while preserving
     HeiseiGothS60.ttf and all working fonts; optionally unwrapping
     BytePair E32Images; optionally applying --prune=safe T2 pruning).
  2. Optionally a gzipped (or raw copied) SYM.ROM for transparent gzip loading.
"""

from __future__ import annotations

import argparse
import gzip
import hashlib
import json
import os
import re
import struct
import sys
import zipfile
import zlib
from dataclasses import dataclass
from typing import Dict, List, Optional, Tuple


E32IMG_SIGNATURE = b"EPOC"
E32_COMPRESS_BYTEPAIR = 0x102822AA
ZIP_FIXED_DATE_TIME = (2008, 1, 1, 0, 0, 0)
SEEKABLE_ROM_MAGIC = b"EKA2ROM1"
SEEKABLE_ROM_VERSION = 1
SEEKABLE_ROM_HEADER_SIZE = 64
SEEKABLE_CHUNK_STORE = 0
SEEKABLE_CHUNK_DEFLATE = 1
SEEKABLE_CHUNK_ZERO = 2
SEEKABLE_CHUNK_FILL_FF = 3
DEFAULT_ROM_CHUNK_SIZE = 16384


@dataclass
class ArchiveEntry:
    rel_orig: str
    rel_lower: str
    data: bytes


@dataclass
class RomFileSpan:
    rel_orig: str
    rel_lower: str
    addr_lin: int
    offset: int
    size: int
    data: bytes


@dataclass
class RomLayout:
    rom_base: int
    rom_size: int
    dir_spans: List[Tuple[int, int]]
    files: Dict[str, RomFileSpan]


def _is_gzip(data: bytes) -> bool:
    return len(data) >= 2 and data[0] == 0x1F and data[1] == 0x8B


def _is_seekable_rom(data: bytes) -> bool:
    return len(data) >= SEEKABLE_ROM_HEADER_SIZE and data[:8] == SEEKABLE_ROM_MAGIC


def decode_seekable_rom(data: bytes) -> bytes:
    if not _is_seekable_rom(data):
        raise ValueError("Not an EKA2ROM1 seekable ROM container")
    (
        version,
        flags,
        chunk_size,
        chunk_count,
        raw_size,
        _rom_base,
        _rom_size,
        index_offset,
        _meta_offset,
        _meta_comp_size,
        _meta_raw_size,
        raw_crc32,
        _reserved,
    ) = struct.unpack_from("<IIIIQIIIIIIII", data, 8)
    if version != SEEKABLE_ROM_VERSION or flags != 0:
        raise ValueError(f"Unsupported EKA2ROM1 version={version} flags={flags}")
    if chunk_size < 4096 or chunk_size > 262144 or (chunk_size & (chunk_size - 1)) != 0:
        raise ValueError(f"Invalid EKA2ROM1 chunk_size={chunk_size}")
    expected_chunks = (raw_size + chunk_size - 1) // chunk_size
    if chunk_count != expected_chunks:
        raise ValueError(f"Chunk count mismatch: {chunk_count} != {expected_chunks}")
    out = bytearray(raw_size)
    for ci in range(chunk_count):
        data_offset, comp_size, cflags = struct.unpack_from("<QII", data, index_offset + ci * 16)
        method = cflags & 3
        off = ci * chunk_size
        raw_len = min(chunk_size, raw_size - off)
        if method == SEEKABLE_CHUNK_ZERO:
            pass
        elif method == SEEKABLE_CHUNK_FILL_FF:
            out[off : off + raw_len] = b"\xff" * raw_len
        elif method == SEEKABLE_CHUNK_STORE:
            chunk = data[data_offset : data_offset + comp_size]
            if len(chunk) != raw_len:
                raise ValueError(f"Stored chunk {ci} length mismatch")
            out[off : off + raw_len] = chunk
        elif method == SEEKABLE_CHUNK_DEFLATE:
            chunk = zlib.decompress(data[data_offset : data_offset + comp_size], -zlib.MAX_WBITS)
            if len(chunk) != raw_len:
                raise ValueError(f"Deflated chunk {ci} length mismatch")
            out[off : off + raw_len] = chunk
        else:
            raise ValueError(f"Unknown chunk method {method}")
    raw_bytes = bytes(out)
    if raw_crc32 != 0 and (zlib.crc32(raw_bytes) & 0xFFFFFFFF) != raw_crc32:
        raise ValueError("EKA2ROM1 CRC32 mismatch")
    return raw_bytes


def read_rom_bytes(path: str) -> bytes:
    with open(path, "rb") as f:
        raw = f.read()
    if _is_seekable_rom(raw):
        return decode_seekable_rom(raw)
    if _is_gzip(raw):
        return gzip.decompress(raw)
    return raw


def parse_rom_layout(rom_data: bytes) -> RomLayout:
    if len(rom_data) < 512:
        raise ValueError(f"ROM image too small ({len(rom_data)} bytes)")
    rom_base, rom_size, root_dir_list_addr = struct.unpack_from("<III", rom_data, 140)
    rdl_off = root_dir_list_addr - rom_base
    if rdl_off < 0 or rdl_off + 4 > len(rom_data):
        raise ValueError("Invalid ROM root_dir_list offset")

    num_roots = struct.unpack_from("<I", rom_data, rdl_off)[0]
    dir_spans: List[Tuple[int, int]] = [
        (0, 512),
        (rdl_off, min(len(rom_data), rdl_off + 4 + num_roots * 8)),
    ]
    # Include the EKA2 ROM Exception Search Table (rom_header offset 188) in Tier 0:
    # EUser binary-searches it on every Symbian TRAP/Leave unwind from ROM code.
    # On EKA1 (rom_base == 0x50000000), offset 188 is display size_y, not an exception table.
    if rom_base != 0x50000000 and len(rom_data) >= 196:
        (exc_tab_addr,) = struct.unpack_from("<I", rom_data, 188)
        exc_off = exc_tab_addr - rom_base
        if 512 <= exc_off and exc_off + 4 <= len(rom_data):
            (exc_count,) = struct.unpack_from("<I", rom_data, exc_off)
            if 0 < exc_count <= 262144:
                exc_end = min(len(rom_data), exc_off + 4 + exc_count * 4)
                dir_spans.append((exc_off, exc_end))
    files: Dict[str, RomFileSpan] = {}
    visited_dirs: set[int] = set()

    def walk_dir(dir_off: int, prefix: str) -> None:
        if dir_off < 0 or dir_off + 4 > len(rom_data) or dir_off in visited_dirs:
            return
        visited_dirs.add(dir_off)
        dsize = struct.unpack_from("<I", rom_data, dir_off)[0]
        loop_end = min(len(rom_data), dir_off + dsize)
        dir_spans.append((dir_off, loop_end))
        pos = dir_off + 4
        # Match EKA2L1 rom.cpp::read_rom_dir(): loop while (tell() - dir_off) < dsize.
        while pos < loop_end and pos + 10 <= len(rom_data):
            esz, eaddr, attrib, nlen = struct.unpack_from("<IIBB", rom_data, pos)
            pos += 10
            name_end = pos + nlen * 2
            if name_end > len(rom_data):
                break
            name = rom_data[pos:name_end].decode("utf-16le", errors="replace")
            pos = name_end
            if pos % 4 != 0:
                pos += 2
            rel = f"{prefix}/{name}" if prefix else name
            if attrib & 0x10:
                walk_dir(eaddr - rom_base, rel)
            else:
                eoff = eaddr - rom_base
                if esz == 0:
                    files[rel.lower()] = RomFileSpan(
                        rel_orig=rel, rel_lower=rel.lower(), addr_lin=eaddr, offset=max(0, eoff), size=0, data=b""
                    )
                elif 0 <= eoff <= len(rom_data) and eoff + esz <= len(rom_data):
                    files[rel.lower()] = RomFileSpan(
                        rel_orig=rel,
                        rel_lower=rel.lower(),
                        addr_lin=eaddr,
                        offset=eoff,
                        size=esz,
                        data=rom_data[eoff : eoff + esz],
                    )

    for i in range(num_roots):
        off = rdl_off + 4 + i * 8
        if off + 8 > len(rom_data):
            break
        _hw, addr = struct.unpack_from("<II", rom_data, off)
        walk_dir(addr - rom_base, "")

    return RomLayout(rom_base=rom_base, rom_size=rom_size, dir_spans=dir_spans, files=files)


def parse_rom_entries(rom_data: bytes) -> Dict[str, Tuple[str, bytes]]:
    layout = parse_rom_layout(rom_data)
    return {k: (span.rel_orig, span.data) for k, span in layout.files.items()}


def normalize_rel_path(raw: str) -> str:
    s = raw.replace("\\", "/")
    if len(s) >= 3 and s[0].isalpha() and s[1] == ":" and s[2] == "/":
        s = s[3:]
    s = s.strip("/")
    parts = [p for p in s.split("/") if p and p != "."]
    if any(p == ".." for p in parts):
        return ""
    return "/".join(parts)


def parse_rpkg_or_zip(path: str) -> List[ArchiveEntry]:
    with open(path, "rb") as f:
        magic = f.read(4)

    if magic[:2] == b"PK":
        entries: List[ArchiveEntry] = []
        with zipfile.ZipFile(path, "r") as zf:
            for info in zf.infolist():
                if info.is_dir():
                    continue
                rel = normalize_rel_path(info.filename)
                if not rel:
                    continue
                entries.append(ArchiveEntry(rel_orig=rel, rel_lower=rel.lower(), data=zf.read(info)))
        return entries

    entries = []
    with open(path, "rb") as f:
        hdr = f.read(16)
        if len(hdr) != 16:
            raise ValueError("Truncated RPKG header")
        m0, m1, m2, m3 = struct.unpack("<4I", hdr)
        if (m0, m1, m2) != (ord("R"), ord("P"), ord("K")) or m3 not in (ord("G"), ord("2")):
            raise ValueError("Input is neither PKZIP nor RPKG/RPK2")
        is_v1 = m3 == ord("G")
        tail_need = 8 if is_v1 else 16
        if len(f.read(tail_need)) != tail_need:
            raise ValueError("Truncated RPKG header tail")

        while True:
            ehdr = f.read(24)
            if not ehdr:
                break
            if len(ehdr) != 24:
                raise ValueError("Truncated RPKG entry header")
            _attrib, _mtime, path_len = struct.unpack("<QQQ", ehdr)
            raw_path = f.read(path_len * 2)
            if len(raw_path) != path_len * 2:
                raise ValueError("Truncated RPKG entry path")
            sz_raw = f.read(8)
            if len(sz_raw) != 8:
                raise ValueError("Truncated RPKG entry size")
            (data_size,) = struct.unpack("<Q", sz_raw)
            payload = f.read(data_size)
            if len(payload) != data_size:
                raise ValueError("Truncated RPKG entry payload")
            path_str = raw_path.decode("utf-16le", errors="replace")
            rel = normalize_rel_path(path_str)
            if not rel:
                continue
            entries.append(ArchiveEntry(rel_orig=rel, rel_lower=rel.lower(), data=payload))
    return entries


def is_install_metadata_entry(rel_lower: str) -> bool:
    if rel_lower.startswith("resource/versions/") or rel_lower.startswith("system/versions/"):
        return True
    if rel_lower in (
        "resource/bootdata/languages.txt",
        "system/bootdata/languages.txt",
        "resource/apps/productinfo.ini",
        "sys/bin/hal.dll",
        "system/libs/hal.dll",
    ):
        return True
    if (
        rel_lower.startswith("system/install/series")
        or rel_lower.startswith("system/install/uiq")
        or rel_lower.startswith("system/install/dev")
        or rel_lower.startswith("system/install/sonyericsson")
    ):
        return True
    return False


def has_truetype_glyph_tables(font_data: bytes) -> bool:
    """Mirror EKA2L1 freetype_font_adapter.cpp::has_truetype_glyph_tables().

    Compact Monotype ROM fonts (e.g. S60SC.ccc, S60TCHK.ccc) keep SFNT headers
    with a glyf table, but compress loca/hmtx below the minimum TrueType size
    expected by FreeType, causing EKA2L1 to reject them at boot.
    """
    if len(font_data) < 12:
        return True
    sfnt_ver = font_data[:4]
    if sfnt_ver not in (b"\x00\x01\x00\x00", b"true"):
        return True
    num_tables = struct.unpack_from(">H", font_data, 4)[0]
    if 12 + num_tables * 16 > len(font_data):
        return True

    tables: Dict[bytes, Tuple[int, int]] = {}
    for i in range(num_tables):
        tag, _csum, off, length = struct.unpack_from(">4sIII", font_data, 12 + i * 16)
        tables[tag] = (off, length)

    if b"glyf" not in tables:
        return True
    for req in (b"head", b"maxp", b"hhea", b"loca", b"hmtx"):
        if req not in tables:
            return False

    head_off, head_len = tables[b"head"]
    maxp_off, maxp_len = tables[b"maxp"]
    hhea_off, hhea_len = tables[b"hhea"]
    _loca_off, loca_len = tables[b"loca"]
    _hmtx_off, hmtx_len = tables[b"hmtx"]

    if head_len < 52 or head_off + 52 > len(font_data):
        return False
    if maxp_len < 6 or maxp_off + 6 > len(font_data):
        return False
    if hhea_len < 36 or hhea_off + 36 > len(font_data):
        return False

    index_to_loc_format = struct.unpack_from(">h", font_data, head_off + 50)[0]
    num_glyphs = struct.unpack_from(">H", font_data, maxp_off + 4)[0]
    num_hmetrics = struct.unpack_from(">H", font_data, hhea_off + 34)[0]

    if num_hmetrics > num_glyphs:
        return False

    loca_needed = (num_glyphs + 1) * (2 if index_to_loc_format == 0 else 4)
    if loca_len < loca_needed:
        return False

    hmtx_needed = num_hmetrics * 4 + (num_glyphs - num_hmetrics) * 2
    if hmtx_len < hmtx_needed:
        return False

    return True


def is_rejected_compact_font(rel_lower: str, data: bytes) -> bool:
    if not rel_lower.startswith("resource/fonts/"):
        return False
    return not has_truetype_glyph_tables(data)


def _bytepair_decompress(buf: bytes, max_out: int) -> bytes:
    if not buf:
        return b""
    lut1 = list(range(256))
    lut2 = [0] * 256
    pos = 0
    total_pair = buf[pos]
    pos += 1
    marker = -1

    if total_pair:
        if pos >= len(buf):
            raise ValueError("BytePair truncated marker")
        marker = buf[pos]
        pos += 1
        lut1[marker] = (~marker) & 0xFF
        if total_pair < 32:
            if pos + 3 * total_pair > len(buf):
                raise ValueError("BytePair truncated short pair table")
            for _ in range(total_pair):
                b = buf[pos]
                p1 = buf[pos + 1]
                p2 = buf[pos + 2]
                pos += 3
                lut1[b] = p1
                lut2[b] = p2
        else:
            if pos + 32 > len(buf):
                raise ValueError("BytePair truncated bitmask")
            mask = buf[pos : pos + 32]
            pos += 32
            rem = total_pair
            for b in range(256):
                if mask[b >> 3] & (1 << (b & 7)):
                    if pos + 2 > len(buf):
                        raise ValueError("BytePair truncated pair entry")
                    lut1[b] = buf[pos]
                    lut2[b] = buf[pos + 1]
                    pos += 2
                    rem -= 1
            if rem != 0:
                raise ValueError("BytePair bitmask count mismatch")

    out = bytearray()
    stack: List[int] = []
    n = len(buf)
    while pos < n and len(out) < max_out:
        b = buf[pos]
        pos += 1
        if b == marker:
            if pos >= n:
                raise ValueError("BytePair truncated escaped byte")
            out.append(buf[pos])
            pos += 1
            continue
        p1 = lut1[b]
        if p1 == b:
            out.append(b)
            continue
        while True:
            while p1 != b:
                stack.append(lut2[b])
                b = p1
                p1 = lut1[b]
            out.append(p1)
            if len(out) >= max_out or not stack:
                break
            b = stack.pop()
            p1 = lut1[b]
    return bytes(out)


def _read_bytepair_section(data: bytes, pos: int, expected_size: int) -> Tuple[bytes, int]:
    if pos + 10 > len(data):
        raise ValueError("Truncated BytePair index table header")
    _size_of_data, _decompressed_size, num_pages = struct.unpack_from("<IIH", data, pos)
    pos += 10
    if pos + num_pages * 2 > len(data):
        raise ValueError("Truncated BytePair page size table")
    page_sizes = struct.unpack_from(f"<{num_pages}H", data, pos)
    pos += num_pages * 2

    out = bytearray()
    remaining = expected_size
    for psz in page_sizes:
        if pos + psz > len(data):
            raise ValueError("Truncated BytePair page payload")
        page_raw = data[pos : pos + psz]
        pos += psz
        want = min(remaining, 4096)
        dec = _bytepair_decompress(page_raw, want)
        out.extend(dec)
        remaining -= len(dec)
    return bytes(out), pos


def _checked_uid_crc(u1: int, u2: int, u3: int) -> int:
    # Standard Symbian E32 checked UID CRC-CCITT over even/odd bytes.
    raw = struct.pack("<III", u1, u2, u3)

    def crc16_ccitt(bs: bytes) -> int:
        crc = 0
        for byte in bs:
            crc ^= byte << 8
            for _ in range(8):
                if crc & 0x8000:
                    crc = ((crc << 1) ^ 0x1021) & 0xFFFF
                else:
                    crc = (crc << 1) & 0xFFFF
        return crc

    even_crc = crc16_ccitt(raw[0::2])
    odd_crc = crc16_ccitt(raw[1::2])
    return (odd_crc << 16) | even_crc


def try_unwrap_bytepair_e32img(data: bytes) -> Optional[bytes]:
    if len(data) < 128:
        return None
    if data[16:20] != E32IMG_SIGNATURE:
        return None
    u1, u2, u3, check = struct.unpack_from("<IIII", data, 0)
    if _checked_uid_crc(u1, u2, u3) != check:
        return None
    (comp_type,) = struct.unpack_from("<I", data, 28)
    if comp_type != E32_COMPRESS_BYTEPAIR:
        return None
    (flags,) = struct.unpack_from("<I", data, 44)
    header_format = (flags >> 24) & 0xF
    if header_format == 0:
        return None
    (code_size,) = struct.unpack_from("<I", data, 48)
    (code_offset,) = struct.unpack_from("<I", data, 100)
    (uncompressed_size,) = struct.unpack_from("<I", data, 124)

    if code_offset < 128 or code_offset >= len(data):
        return None
    if code_size > uncompressed_size or uncompressed_size > 64 * 1024 * 1024:
        return None

    try:
        code_bytes, pos = _read_bytepair_section(data, code_offset, code_size)
        rest_expected = uncompressed_size - code_size
        if rest_expected > 0:
            rest_bytes, pos = _read_bytepair_section(data, pos, rest_expected)
        else:
            rest_bytes = b""
    except ValueError:
        return None

    if len(code_bytes) != code_size or len(rest_bytes) != (uncompressed_size - code_size):
        return None

    header = bytearray(data[:code_offset])
    struct.pack_into("<I", header, 28, 0)  # compression_type = 0 (uncompressed)
    return bytes(header) + code_bytes + rest_bytes


def is_safe_prune_t2(rel_lower: str) -> bool:
    """Optional --prune=safe (T2) filter removing non-game OEM media & help bloat."""
    if is_install_metadata_entry(rel_lower):
        return False
    protected_prefixes = (
        "sys/bin/",
        "system/libs/",
        "system/programs/",
        "resource/fonts/",
        "resource/versions/",
        "resource/bootdata/",
        "private/10003a3f/",
        "private/10202be9/",
        "private/10205054/",
        "private/10009d8f/",
        "resource/apps/",
        "resource/skins/",
    )
    if rel_lower.startswith(protected_prefixes):
        return False

    prune_prefixes = (
        "data/sounds/",
        "data/videos/",
        "data/images/",
        "data/others/",
        "system/data/sis/",
        "system/data/midp2/preinstall/",
        "resource/help/",
        "resource/xhtml/",
        "resource/java/",
        "resource/messaging/",
        "private/102072c4/",
    )
    if rel_lower.startswith(prune_prefixes):
        return True
    return False


_LOCALE_RSC_RE = re.compile(r"\.(?:rsc|r\d{2,3})$")

_COLD_SYSTEM_DATA_PREFIXES = (
    "system/data/sis/",
    "system/data/midp2/",
    "system/data/rsm/",
    "system/data/templates/",
)


def boot_locality_sort_key(entry: ArchiveEntry) -> Tuple[int, int, str]:
    """Order entries so boot-hot files pack tightly at offset 0 of the ROFS ZIP."""
    p = entry.rel_lower

    # Tier 0: install_rpkg device identification metadata (fits inside Block 0).
    if is_install_metadata_entry(p):
        return (0, 0, p)

    # Tier 1a: core Symbian server boot registries, Feature Registry (102744ca),
    # ECom/CenRep/AppList/Skin registries, stub SIS descriptors, CDL descriptors,
    # bootdata, UIKLAF, and window server wsini.ini.
    if p.startswith((
        "private/10003a3f/",
        "private/10009d8f/",
        "private/10207114/",
        "private/10202be9/",
        "private/10205054/",
        "private/102744ca/",
        "private/10003b20/",
        "sys/hash/",
        "system/install/",
        "resource/bootdata/",
        "resource/cdl/",
        "resource/uiklaf/",
    )) or p == "system/data/wsini.ini":
        return (1, 0, p)

    # Tier 1b: primary-locale (.rsc / .r01) Avkon & Eikon framework resources;
    # keep non-primary locale duplicates out of the hot prefix.
    if p.startswith(("resource/avkon", "resource/eik", "resource/akn")):
        if p.endswith((".rsc", ".r01")):
            return (1, 1, p)
        return (4, 1, p)

    # Tier 1c: primary-locale (.rsc / .r01) applist localization resources.
    if p.startswith("resource/apps/") and _LOCALE_RSC_RE.search(p):
        if p.endswith((".rsc", ".r01")):
            return (1, 2, p)
        if p.endswith((".r31", ".r96", ".r158", ".r159")):
            return (4, 2, p)
        return (4, 3, p)

    # Tier 1d: core Avkon FEP binary & core Avkon UI bitmap/icon pack loaded on every boot.
    if p in ("sys/bin/avkonfep.dll", "resource/apps/avkon2.mbm", "resource/apps/avkon2.mif"):
        return (1, 3, p)

    # Tier 2: active fonts (smaller Latin TTFs first, larger CJK font immediately after).
    if p.startswith("resource/fonts/"):
        return (2, len(entry.data), p)

    # Tier 3: active skins first, then applist launcher icons (*_aif.mif/mbm),
    # then compact S60 system icon packs (<= 192 KiB raw).
    if p.startswith("resource/skins/"):
        return (3, 0, p)

    if p.startswith("resource/apps/") and (p.endswith("_aif.mif") or p.endswith("_aif.mbm")):
        return (3, 1, p)

    if p.startswith("resource/apps/") and p.endswith((".mif", ".mbm")):
        if len(entry.data) <= 196608:
            return (3, 2, p)
        return (4, 4, p)

    # Tier 4: remaining framework resources, ECom plugin manifests, error/charconv tables,
    # and secondary-locale resources.
    if p.startswith((
        "resource/plugins/",
        "resource/charconv/",
        "resource/errors/",
        "resource/fep/",
        "resource/starter",
        "resource/common",
        "resource/errorres",
    )):
        return (4, 0, p)

    if p.startswith("resource/") and not p.startswith((
        "resource/help/",
        "resource/java/",
        "resource/messaging/",
        "resource/xhtml/",
    )):
        if p.endswith((".rsc", ".r01", ".r31", ".r96", ".r158", ".r159")):
            return (4, 5, p)
        if p.endswith((".mbm", ".mif")):
            return (4, 6, p)

    # Tier 6: cold OEM media, installers, help, Java midlets, browser/messaging assets pushed to the tail.
    if p.startswith((
        "data/",
        "resource/help/",
        "resource/java/",
        "resource/messaging/",
        "resource/xhtml/",
        "private/102072c4/",
    )) or p.endswith((".mp4", ".3gp", ".aac", ".mp3", ".mid", ".wav", ".amr", ".swf", ".jpg", ".jpeg", ".png")):
        return (6, 0, p)

    if p.startswith("system/data/"):
        if p.startswith(_COLD_SYSTEM_DATA_PREFIXES) or p.endswith((".sis", ".sisx", ".jar")):
            return (6, 0, p)
        return (5, 1, p)

    # Tier 5: remaining ROFS sys/bin DLLs, private/, and resource/ files.
    if p.startswith(("sys/bin/", "system/libs/", "system/programs/")):
        return (5, 0, p)

    return (5, 2, p)


def symbian_checked_uid_extra(data: bytes) -> bytes:
    """Build standard PKZIP extra field 0x5953 ('SY') caching Symbian CheckedUid and E32Image SID.

    Format:
      - dsz == 0:  entry has no valid Symbian CheckedUid (so E32Image SID is also 0).
      - dsz == 16: entry has valid Symbian CheckedUid (u1, u2, u3) + E32Image V-header
                   secure_id (0 when not a V-format E32Image).

    Allows EKA2L1 rpkg_directory::get_next_entry(), EFSRV entry_info, and
    sis_script_interpreter::read_executable_sid() to resolve UIDs and SIDs directly
    from the ZIP Central Directory without fetching entry payload blocks.
    """
    if len(data) >= 16:
        u1, u2, u3, declared_crc = struct.unpack_from("<IIII", data, 0)
        if _checked_uid_crc(u1, u2, u3) == declared_crc:
            sid = 0
            if len(data) >= 132 and data[16:20] == E32IMG_SIGNATURE:
                (flags,) = struct.unpack_from("<I", data, 44)
                header_format = (flags >> 24) & 0xF
                if header_format == 2:
                    (sid,) = struct.unpack_from("<I", data, 128)
            return struct.pack("<HHIIII", 0x5953, 16, u1, u2, u3, sid)
    return struct.pack("<HH", 0x5953, 0)


def _deflate_raw(data: bytes, level: int) -> bytes:
    co = zlib.compressobj(level, zlib.DEFLATED, -zlib.MAX_WBITS)
    return co.compress(data) + co.flush()


def _deflate_size(data: bytes, level: int) -> int:
    return len(_deflate_raw(data, level))


_ROM_CDL_HEX_DLL_RE = re.compile(r"^[0-9a-f]{8}\.dll$")

_ROM_TIER1_EXACT_BINS = frozenset({
    # Core Symbian base / kernel-side helpers / domain & logging services
    "ekdata.dll", "ektran.dll", "erofs.fsy", "efile.exe", "estart.exe", "ewsrv.exe",
    "apsexe.exe", "d_exc.exe", "initialiselocale.exe", "cdlserver.exe",
    "domainsrv.exe", "domaincli.dll", "domainpolicy.dll",
    "flogger.dll", "flogsvr.exe", "liblogger.dll",
    "bsul.dll", "bsulinifile.dll", "cinidata.dll",
    "featreg.dll", "featdiscovery.dll",
    # Core UI, graphics, text, animation, and view architecture libraries
    "egul.dll", "gfxtrans.dll", "gfxtransadapter.dll", "animation.dll",
    "bmpanim.dll", "bmpansrv.dll", "fontprovider.dll", "fontutils.dll",
    "linebreak.dll", "palette.dll", "lookuptable.dll",
    "grid.dll", "clock.dll", "clocka.dll", "print.dll", "prev.dll",
    "viewcli.dll", "viewsrv.dll", "baksrv.dll", "baksrvs.exe",
    "postingsurfacefactory.dll", "accel2d.dll", "wsgraphicdrawer.dll",
    "tfxserverclient.dll", "transitionserver.dll",
    "svgengine.dll", "svgcodec.dll", "imageconversion.dll", "fepbase.dll",
    # Image Conversion Library (ICL) bitmap/sprite codecs
    "pngcodec.dll", "gifcodec.dll", "mbmcodec.dll", "bmpcodec.dll", "tiffcodec.dll",
    "wmfcodec.dll", "icocodec.dll", "otacodec.dll", "wbmpcodec.dll", "jp2kcodec.dll",
    "jpegopticldecplugin.dll", "gifscaler.dll", "imagetransformresolver.dll",
    "exifutility.dll", "mngimagedisplay.dll",
    # Multimedia, OpenC POSIX backend, TLS/HTTP, and S60 platform helpers
    "mmfcontrollerframework.dll", "mmfstandardcustomcommands.dll",
    "drmaudioplayutility.dll", "c32.dll", "commdb.dll", "commsdat.dll",
    "etel.dll", "etelmm.dll", "etel3rdparty.dll",
    "backend.dll", "ssl.dll", "x509.dll", "x500.dll", "pkixcert.dll", "wtlscert.dll",
    "crypto.dll", "securesocket.dll", "http.dll", "inetprotutil.dll",
    "swtlstokentypeplugin.dll", "transporthandler.dll", "netmeta.dll", "subconparams.dll",
    "shimnotifiercli.dll", "shimnotifiersvr.exe",
    "ecam.dll", "ode.dll", "ganes.dll", "libvgi.dll", "stmgesturefw.dll",
})

_ROM_TIER1_BOOT_BIN_PREFIXES = (
    # Core Symbian EKA2 base / libc / runtime libraries (ekern.exe is HLE'd -> Tier 2)
    "euser", "efsrv", "e32", "estor", "bafl", "hal", "sysutil",
    "featmgr", "centralrepository", "cenrep", "ecom", "ezlib", "charconv",
    "f32", "edisp", "exstart", "drtaeabi", "scppnwdl", "dfpaeabi",
    "dfprvct", "drtrvct", "usrt", "estlib", "econs", "etul", "edll", "eexe",
    "libc", "libm", "libpthread", "libdl", "libz.", "libstdcpp", "stdcpp", "libcrt0",
    # Core windowing, graphics, fonts, skins, UI framework
    "fbs", "fnt", "freetype", "gdi", "bitgdi", "scdv", "ws32", "wserv",
    "apgrfx", "apparc", "apmime", "apfile", "aplist",
    "cone", "eik", "avkon", "akn", "uiklaf", "uikon", "cdlengine",
    "skin", "commonengine", "oommonitor", "goommonitor",
    "alf", "hitchcock", "huirenderer", "touch", "tactile",
    "platformenv", "directorylocalizer", "numbergrouping", "starter", "s60",
    # Graphics, audio policy, vibration/backlight, and input APIs used by Symbian games
    "libgles", "libegl", "egl", "gles", "openvg", "libopenvg", "opengl",
    "mediaclient", "devsound", "icl", "nvg", "esock", "insock", "sensrv",
    "hwrm", "remcon", "audiopolicy", "audiooutput", "audioinput",
)

# Large optional/HLE-bypassed servers & codecs demoted from Tier 1 to Tier 2 so
# they do not pad the boot-hot prefix while remaining immediately after Tier 1.
_ROM_TIER2_WARM_BIN_PREFIXES = (
    "ekern", "libcrypto", "libssl", "aknoldstylenotif", "eiksrvui",
    "devsoundeffect", "mmfdevsound", "mmfserver",
    "hwrmserver", "hwrmfmtx", "remconserver", "audiopolicyserver",
)

_ROM_COLD_OEM_BIN_PREFIXES = (
    "cam", "mcam", "ecam", "video", "browser", "webkit", "wml", "rss", "feeds",
    "msg", "msv", "sms", "mms", "imap", "pop3", "smtp", "email", "mail", "bio",
    "phone", "pbk", "cnt", "calen", "agenda", "clock", "note", "calc", "voice",
    "voip", "sip", "sim", "sat", "ussd", "call", "logs", "speeddial",
    "bt", "obex", "wlan", "wifi", "usb", "irda", "sync", "dm", "oma", "fota",
    "vpn", "upnp", "dlna", "midp", "java", "j9", "jvm", "jrt", "lbs", "epos",
    "lmk", "wmdrm", "hlp", "help", "welcome", "wizard", "fmradio", "radio",
    "podcast", "music", "mpx", "gallery", "mgx", "photos", "realplayer",
    "helix", "hx", "nokia", "ovi", "store", "maps", "nav", "syncml",
    "sipsw", "im", "chat", "ptt", "poc", "push", "wappush", "supl",
    "devdiag", "diag", "test", "demo", "tutorial", "screensaver", "themes",
)


def rom_entry_locality_tier(rel_lower: str, size: int = 0) -> int:
    """Classify a SYM.ROM entry into a generic Symbian OS locality tier (1=hot, 2=warm/CDL, 3=other, 4=cold)."""
    if not rel_lower.startswith(("sys/bin/", "system/libs/", "system/programs/")):
        # Non-binary ROM files (charconv, private registries, sys/data) are tiny and boot-hot.
        return 1
    base = rel_lower.rsplit("/", 1)[-1]
    if base in _ROM_TIER1_EXACT_BINS:
        return 1
    if _ROM_CDL_HEX_DLL_RE.match(base):
        # Compact CDL/layout/skin DLLs go in Tier 1; multi-resolution megabyte CDL tables go in Tier 2.
        return 1 if size <= 262144 else 2
    if base.startswith(_ROM_TIER2_WARM_BIN_PREFIXES):
        return 2
    if base.startswith(_ROM_TIER1_BOOT_BIN_PREFIXES):
        return 1
    if base.startswith(_ROM_COLD_OEM_BIN_PREFIXES):
        return 4
    return 3


def build_rom_entry_meta_table(layout: RomLayout, level: int = 6) -> Tuple[bytes, int, int]:
    """Build DEFLATE-compressed CheckedUid + E32Image SID cache for all non-empty SYM.ROM entries."""
    best_by_addr: Dict[int, RomFileSpan] = {}
    for span in layout.files.values():
        if span.size == 0:
            continue
        prev = best_by_addr.get(span.addr_lin)
        if prev is None or span.size > prev.size:
            best_by_addr[span.addr_lin] = span

    records: List[Tuple[int, int, int, int, int, int]] = []
    for addr_lin in sorted(best_by_addr):
        span = best_by_addr[addr_lin]
        data = span.data
        u1 = u2 = u3 = 0xDEADBEEF
        sid = 0
        mflags = 0
        if len(data) >= 4:
            (u1,) = struct.unpack_from("<I", data, 0)
        if len(data) >= 8:
            (u2,) = struct.unpack_from("<I", data, 4)
        if len(data) >= 12:
            (u3,) = struct.unpack_from("<I", data, 8)
            mflags |= 4
        if len(data) >= 16:
            (declared_crc,) = struct.unpack_from("<I", data, 12)
            if _checked_uid_crc(u1, u2, u3) == declared_crc:
                mflags |= 1
                if len(data) >= 132 and data[16:20] == E32IMG_SIGNATURE:
                    (eflags,) = struct.unpack_from("<I", data, 44)
                    if ((eflags >> 24) & 0xF) == 2:
                        (sid,) = struct.unpack_from("<I", data, 128)
                        mflags |= 2
        records.append((addr_lin, u1, u2, u3, sid, mflags))

    raw = bytearray(struct.pack("<I", len(records)))
    for rec in records:
        raw.extend(struct.pack("<IIIIII", *rec))
    raw_bytes = bytes(raw)
    comp = _deflate_raw(raw_bytes, level)
    return comp, len(raw_bytes), len(records)


def encode_seekable_rom(
    rom_data: bytes,
    chunk_size: int = DEFAULT_ROM_CHUNK_SIZE,
    level: int = 6,
) -> Tuple[bytes, Dict[str, object]]:
    """Encode raw SYM.ROM bytes into a lossless locality-sorted EKA2ROM1 container."""
    if chunk_size < 4096 or chunk_size > 262144 or (chunk_size & (chunk_size - 1)) != 0:
        raise ValueError(f"chunk_size must be a power of 2 in [4096, 262144], got {chunk_size}")
    layout = parse_rom_layout(rom_data)
    raw_size = len(rom_data)
    chunk_count = (raw_size + chunk_size - 1) // chunk_size

    # Assign each chunk its hottest overlapping tier (0=header/dirs/exctab, 1=hot OS, 2=warm/CDL, 3=other, 4=cold OEM).
    chunk_tiers = [4] * chunk_count
    chunk_tiers[0] = 0
    for start, end in layout.dir_spans:
        if end <= start:
            continue
        c0 = max(0, start // chunk_size)
        c1 = min(chunk_count - 1, (end - 1) // chunk_size)
        for ci in range(c0, c1 + 1):
            chunk_tiers[ci] = 0

    for span in layout.files.values():
        if span.size == 0:
            continue
        tier = rom_entry_locality_tier(span.rel_lower, span.size)
        c0 = max(0, span.offset // chunk_size)
        c1 = min(chunk_count - 1, (span.offset + span.size - 1) // chunk_size)
        for ci in range(c0, c1 + 1):
            if tier < chunk_tiers[ci]:
                chunk_tiers[ci] = tier

    # Order chunks physically by (tier, logical chunk index) to keep each DLL/tier contiguous.
    physical_order = sorted(range(chunk_count), key=lambda ci: (chunk_tiers[ci], ci))

    meta_comp, meta_raw_size, meta_entries = build_rom_entry_meta_table(layout, level=level)
    index_offset = SEEKABLE_ROM_HEADER_SIZE
    index_bytes = chunk_count * 16
    meta_offset = index_offset + index_bytes
    payload_start = meta_offset + len(meta_comp)

    index_entries: List[Tuple[int, int, int]] = [(0, 0, 0)] * chunk_count
    payloads: List[bytes] = []
    cur_off = payload_start
    method_counts = {
        SEEKABLE_CHUNK_STORE: 0,
        SEEKABLE_CHUNK_DEFLATE: 0,
        SEEKABLE_CHUNK_ZERO: 0,
        SEEKABLE_CHUNK_FILL_FF: 0,
    }
    tier_end_offsets: Dict[int, int] = {}
    tier_chunk_counts: Dict[int, int] = {}

    zero_full = b"\x00" * chunk_size
    ff_full = b"\xff" * chunk_size

    for ci in physical_order:
        off = ci * chunk_size
        raw_chunk = rom_data[off : off + chunk_size]
        raw_len = len(raw_chunk)
        tier = chunk_tiers[ci]
        tier_chunk_counts[tier] = tier_chunk_counts.get(tier, 0) + 1

        if raw_chunk == (zero_full if raw_len == chunk_size else b"\x00" * raw_len):
            index_entries[ci] = (0, 0, SEEKABLE_CHUNK_ZERO)
            method_counts[SEEKABLE_CHUNK_ZERO] += 1
        elif raw_chunk == (ff_full if raw_len == chunk_size else b"\xff" * raw_len):
            index_entries[ci] = (0, 0, SEEKABLE_CHUNK_FILL_FF)
            method_counts[SEEKABLE_CHUNK_FILL_FF] += 1
        else:
            comp = _deflate_raw(raw_chunk, level)
            if len(comp) < raw_len:
                index_entries[ci] = (cur_off, len(comp), SEEKABLE_CHUNK_DEFLATE)
                payloads.append(comp)
                cur_off += len(comp)
                method_counts[SEEKABLE_CHUNK_DEFLATE] += 1
            else:
                index_entries[ci] = (cur_off, raw_len, SEEKABLE_CHUNK_STORE)
                payloads.append(raw_chunk)
                cur_off += raw_len
                method_counts[SEEKABLE_CHUNK_STORE] += 1
        tier_end_offsets[tier] = cur_off

    raw_crc32 = zlib.crc32(rom_data) & 0xFFFFFFFF
    header = struct.pack(
        "<8sIIIIQIIIIIIII",
        SEEKABLE_ROM_MAGIC,
        SEEKABLE_ROM_VERSION,
        0,  # flags
        chunk_size,
        chunk_count,
        raw_size,
        layout.rom_base,
        layout.rom_size,
        index_offset,
        meta_offset,
        len(meta_comp),
        meta_raw_size,
        raw_crc32,
        0,  # reserved
    )
    assert len(header) == SEEKABLE_ROM_HEADER_SIZE

    index_blob = bytearray(index_bytes)
    for ci, (doff, csz, cflags) in enumerate(index_entries):
        struct.pack_into("<QII", index_blob, ci * 16, doff, csz, cflags)

    out_bytes = b"".join([header, bytes(index_blob), meta_comp, *payloads])
    rom_stats: Dict[str, object] = {
        "format": "EKA2ROM1",
        "chunkSize": chunk_size,
        "chunkCount": chunk_count,
        "indexBytes": index_bytes,
        "metaEntries": meta_entries,
        "metaCompressedBytes": len(meta_comp),
        "metaRawBytes": meta_raw_size,
        "storeChunks": method_counts[SEEKABLE_CHUNK_STORE],
        "deflateChunks": method_counts[SEEKABLE_CHUNK_DEFLATE],
        "zeroChunks": method_counts[SEEKABLE_CHUNK_ZERO],
        "fillFfChunks": method_counts[SEEKABLE_CHUNK_FILL_FF],
        "tierChunkCounts": tier_chunk_counts,
        "tierEndOffsets": tier_end_offsets,
        "rawCrc32": f"{raw_crc32:08x}",
    }
    return out_bytes, rom_stats


def repack_firmware(
    rom_path: str,
    rpkg_path: str,
    out_rofs_path: str,
    out_rom_path: Optional[str] = None,
    gzip_rom: bool = False,
    seekable_rom: bool = False,
    rom_chunk_size: int = DEFAULT_ROM_CHUNK_SIZE,
    unwrap_bytepair: bool = False,
    prune_mode: str = "none",
    keep_rejected_fonts: bool = False,
    level: int = 6,
) -> Dict[str, object]:
    if gzip_rom and seekable_rom:
        raise ValueError("gzip_rom and seekable_rom are mutually exclusive")
    rom_data = read_rom_bytes(rom_path)
    rom_entries = parse_rom_entries(rom_data)
    raw_entries = parse_rpkg_or_zip(rpkg_path)

    # Deduplicate case-insensitively inside input archive (last entry wins, matching EKA2L1).
    dedup_input: Dict[str, ArchiveEntry] = {}
    for ent in raw_entries:
        dedup_input[ent.rel_lower] = ent

    kept: List[ArchiveEntry] = []
    dropped_rom_dup_count = 0
    dropped_rom_dup_bytes = 0
    dropped_fonts: List[Tuple[str, int]] = []
    pruned_t2_count = 0
    pruned_t2_bytes = 0
    unwrapped_count = 0
    unwrapped_deflate_saved = 0

    for ent in dedup_input.values():
        if not is_install_metadata_entry(ent.rel_lower):
            rom_match = rom_entries.get(ent.rel_lower)
            if rom_match is not None and rom_match[1] == ent.data:
                dropped_rom_dup_count += 1
                dropped_rom_dup_bytes += len(ent.data)
                continue

        if not keep_rejected_fonts and is_rejected_compact_font(ent.rel_lower, ent.data):
            dropped_fonts.append((ent.rel_orig, len(ent.data)))
            continue

        if prune_mode == "safe" and is_safe_prune_t2(ent.rel_lower):
            pruned_t2_count += 1
            pruned_t2_bytes += len(ent.data)
            continue

        payload = ent.data
        if unwrap_bytepair:
            unwrapped = try_unwrap_bytepair_e32img(payload)
            if unwrapped is not None:
                orig_def = _deflate_size(payload, level)
                new_def = _deflate_size(unwrapped, level)
                if new_def < orig_def:
                    unwrapped_count += 1
                    unwrapped_deflate_saved += orig_def - new_def
                    payload = unwrapped

        kept.append(ArchiveEntry(rel_orig=ent.rel_orig, rel_lower=ent.rel_lower, data=payload))

    kept.sort(key=boot_locality_sort_key)

    os.makedirs(os.path.dirname(os.path.abspath(out_rofs_path)), exist_ok=True)
    tier_end_offsets: Dict[int, int] = {}
    stored_count = 0
    deflated_count = 0

    with zipfile.ZipFile(out_rofs_path, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=level) as zf:
        for ent in kept:
            tier = boot_locality_sort_key(ent)[0]
            info = zipfile.ZipInfo(filename=ent.rel_orig, date_time=ZIP_FIXED_DATE_TIME)
            info.external_attr = 0o100644 << 16
            info.extra = symbian_checked_uid_extra(ent.data)
            if len(ent.data) == 0 or _deflate_size(ent.data, level) >= len(ent.data):
                info.compress_type = zipfile.ZIP_STORED
                stored_count += 1
                zf.writestr(info, ent.data, compress_type=zipfile.ZIP_STORED)
            else:
                info.compress_type = zipfile.ZIP_DEFLATED
                deflated_count += 1
                zf.writestr(info, ent.data, compress_type=zipfile.ZIP_DEFLATED, compresslevel=level)
            tier_end_offsets[tier] = zf.fp.tell()

    out_rofs_size = os.path.getsize(out_rofs_path)
    out_rom_size: Optional[int] = None
    out_rom_sha256: Optional[str] = None
    seekable_rom_stats: Optional[Dict[str, object]] = None

    if out_rom_path:
        os.makedirs(os.path.dirname(os.path.abspath(out_rom_path)), exist_ok=True)
        if seekable_rom:
            seekable_bytes, seekable_rom_stats = encode_seekable_rom(
                rom_data, chunk_size=rom_chunk_size, level=level
            )
            with open(out_rom_path, "wb") as raw_out:
                raw_out.write(seekable_bytes)
        elif gzip_rom:
            with open(out_rom_path, "wb") as raw_out:
                with gzip.GzipFile(filename="", mode="wb", fileobj=raw_out, compresslevel=level, mtime=0) as gz:
                    gz.write(rom_data)
        else:
            with open(out_rom_path, "wb") as raw_out:
                raw_out.write(rom_data)
        out_rom_size = os.path.getsize(out_rom_path)
        with open(out_rom_path, "rb") as rf:
            out_rom_sha256 = hashlib.sha256(rf.read()).hexdigest()

    with open(out_rofs_path, "rb") as rf:
        out_rofs_sha256 = hashlib.sha256(rf.read()).hexdigest()

    return {
        "inputRomBytes": len(rom_data),
        "inputRpkgBytes": os.path.getsize(rpkg_path),
        "inputEntries": len(dedup_input),
        "romEntries": len(rom_entries),
        "droppedRomDuplicates": dropped_rom_dup_count,
        "droppedRomDuplicateBytes": dropped_rom_dup_bytes,
        "droppedRejectedFonts": [{"path": p, "bytes": b} for p, b in dropped_fonts],
        "prunedT2Entries": pruned_t2_count,
        "prunedT2Bytes": pruned_t2_bytes,
        "unwrappedBytePairImages": unwrapped_count,
        "unwrappedDeflateSavedBytes": unwrapped_deflate_saved,
        "outputEntries": len(kept),
        "outputStoredEntries": stored_count,
        "outputDeflatedEntries": deflated_count,
        "outputRofsBytes": out_rofs_size,
        "outputRofsSha256": out_rofs_sha256,
        "outputRomBytes": out_rom_size,
        "outputRomSha256": out_rom_sha256,
        "seekableRom": seekable_rom_stats,
        "tierEndOffsets": tier_end_offsets,
    }


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(description="Repack Symbian (SYM.ROM, RPKG) into slim ROFS ZIP + optional seekable/gzip ROM.")
    parser.add_argument("--rom", required=True, help="Input SYM.ROM path (raw, gzipped, or EKA2ROM1 seekable)")
    parser.add_argument("--rpkg", required=True, help="Input RPKG/RPK2 or ROFS ZIP path")
    parser.add_argument("--out-rofs", required=True, help="Output ROFS ZIP path")
    parser.add_argument("--out-rom", help="Optional output SYM.ROM path")
    parser.add_argument("--gzip-rom", action="store_true", help="Gzip-compress --out-rom (requires --out-rom)")
    parser.add_argument("--seekable-rom", action="store_true", help="Emit locality-sorted EKA2ROM1 seekable chunked-DEFLATE ROM (requires --out-rom)")
    parser.add_argument("--rom-chunk-size", type=int, default=DEFAULT_ROM_CHUNK_SIZE, help="Chunk size in bytes for --seekable-rom (power of 2 in 4096..262144, default 16384)")
    parser.add_argument("--unwrap-bytepair", action="store_true", help="Unwrap BytePair E32Images when smaller under DEFLATE")
    parser.add_argument("--prune", choices=("none", "safe"), default="none", help="Pruning mode: none (lossless) or safe (T2 OEM media/help)")
    parser.add_argument("--keep-rejected-fonts", action="store_true", help="Keep compact .ccc fonts rejected by EKA2L1 FreeType")
    parser.add_argument("--level", type=int, default=6, choices=range(1, 10), help="DEFLATE/gzip compression level (1-9, default 6)")
    parser.add_argument("--json", action="store_true", help="Print machine-readable JSON summary")

    args = parser.parse_args(argv)
    if (args.gzip_rom or args.seekable_rom) and not args.out_rom:
        parser.error("--gzip-rom / --seekable-rom requires --out-rom")
    if args.gzip_rom and args.seekable_rom:
        parser.error("--gzip-rom and --seekable-rom are mutually exclusive")

    stats = repack_firmware(
        rom_path=args.rom,
        rpkg_path=args.rpkg,
        out_rofs_path=args.out_rofs,
        out_rom_path=args.out_rom,
        gzip_rom=args.gzip_rom,
        seekable_rom=args.seekable_rom,
        rom_chunk_size=args.rom_chunk_size,
        unwrap_bytepair=args.unwrap_bytepair,
        prune_mode=args.prune,
        keep_rejected_fonts=args.keep_rejected_fonts,
        level=args.level,
    )

    if args.json:
        print(json.dumps(stats, indent=2, sort_keys=True))
    else:
        print(f"Input ROM:   {stats['inputRomBytes'] / 1048576:.2f} MiB ({stats['romEntries']} files)")
        print(f"Input RPKG:  {stats['inputRpkgBytes'] / 1048576:.2f} MiB ({stats['inputEntries']} files)")
        print(f"Dedup ROM:   -{stats['droppedRomDuplicates']} files (-{stats['droppedRomDuplicateBytes'] / 1048576:.2f} MiB raw)")
        if stats["droppedRejectedFonts"]:
            names = ", ".join(f"{x['path']} ({x['bytes'] / 1048576:.2f} MiB)" for x in stats["droppedRejectedFonts"])
            print(f"Drop fonts:  {names}")
        if stats["prunedT2Entries"]:
            print(f"Prune T2:    -{stats['prunedT2Entries']} files (-{stats['prunedT2Bytes'] / 1048576:.2f} MiB raw)")
        if stats["unwrappedBytePairImages"]:
            print(f"Unwrap BP:   {stats['unwrappedBytePairImages']} images (-{stats['unwrappedDeflateSavedBytes'] / 1048576:.2f} MiB deflated)")
        print(f"Output ROFS: {stats['outputRofsBytes'] / 1048576:.2f} MiB ({stats['outputEntries']} files: {stats['outputDeflatedEntries']} deflate, {stats['outputStoredEntries']} store) sha256={stats['outputRofsSha256'][:16]}...")
        if stats["outputRomBytes"] is not None:
            print(f"Output ROM:  {stats['outputRomBytes'] / 1048576:.2f} MiB sha256={stats['outputRomSha256'][:16]}...")
        if stats.get("seekableRom"):
            sr = stats["seekableRom"]
            rtiers = ", ".join(f"T{k}@{v / 1048576:.2f}MiB({sr['tierChunkCounts'].get(k, 0)}ch)" for k, v in sorted(sr["tierEndOffsets"].items()))
            print(f"SeekableROM: chunk={sr['chunkSize'] // 1024}KiB chunks={sr['chunkCount']} (def={sr['deflateChunks']}, store={sr['storeChunks']}, zero={sr['zeroChunks']}, ff={sr['fillFfChunks']}) meta={sr['metaEntries']}({sr['metaCompressedBytes'] / 1024:.1f}KiB) {rtiers}")
        tiers = ", ".join(f"T{k}@{v / 1048576:.2f}MiB" for k, v in sorted(stats["tierEndOffsets"].items()))
        print(f"Tier layout: {tiers}")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
