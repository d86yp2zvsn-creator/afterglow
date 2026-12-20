#!/usr/bin/env python3
"""Fail unless a PE executable has an RT_MANIFEST resource with ID 1 and Common-Controls v6."""
import argparse
from pathlib import Path
import struct
import sys

RT_MANIFEST = 24
MANIFEST_ID = 1
NEEDLE = b"Microsoft.Windows.Common-Controls"


class PeError(Exception):
    pass


def _u16(data, off):
    if off < 0 or off + 2 > len(data):
        raise PeError("truncated u16 at %#x" % off)
    return struct.unpack_from("<H", data, off)[0]


def _u32(data, off):
    if off < 0 or off + 4 > len(data):
        raise PeError("truncated u32 at %#x" % off)
    return struct.unpack_from("<I", data, off)[0]


def _rva_to_file(data, sections, rva):
    for va, vsize, raw_size, raw_ptr in sections:
        span = max(vsize, raw_size)
        if va <= rva < va + span:
            delta = rva - va
            if delta >= raw_size:
                break
            off = raw_ptr + delta
            if off >= len(data):
                break
            return off
    raise PeError("RVA %#x is not in a file-backed section" % rva)


def _resource_entries(data, base, dir_off):
    if base + dir_off + 16 > len(data):
        raise PeError("truncated resource directory at %#x" % (base + dir_off))
    named = _u16(data, base + dir_off + 12)
    count = _u16(data, base + dir_off + 14)
    out = []
    pos = base + dir_off + 16
    for i in range(named + count):
        name = _u32(data, pos + i * 8)
        child = _u32(data, pos + i * 8 + 4)
        out.append((name, child))
    return out


def _resource_subdir(data, base, off):
    if off & 0x80000000:
        return _resource_entries(data, base, off & 0x7FFFFFFF)
    return None


def _resource_leaves(data, base, dir_off):
    leaves = []
    for _name, child in _resource_entries(data, base, dir_off):
        if child & 0x80000000:
            leaves.extend(_resource_leaves(data, base, child & 0x7FFFFFFF))
        else:
            leaves.append(child)
    return leaves


def _find_manifest_entry(data, base, dir_off):
    """Return the offset of the single RT_MANIFEST data leaf.

    Counts every RT_MANIFEST leaf under type 24 across all resource names and
    languages, and requires exactly one, with an integer ID of 1.
    """
    found = []
    for typ, child in _resource_entries(data, base, dir_off):
        if typ & 0x80000000 or typ != RT_MANIFEST:
            continue
        if not child & 0x80000000:
            raise PeError("RT_MANIFEST entry is not a resource directory")
        for ident, child2 in _resource_subdir(data, base, child):
            if child2 & 0x80000000:
                leaves = _resource_leaves(data, base, child2 & 0x7FFFFFFF)
            else:
                leaves = [child2]
            if leaves:
                found.append((leaves, None if ident & 0x80000000 else ident))
    total = sum(len(leaves) for leaves, _ident in found)
    if total == 0:
        raise PeError("no RT_MANIFEST resource found")
    if total != 1:
        raise PeError("expected exactly one RT_MANIFEST resource, found %d" % total)
    leaves, ident = found[0]
    if ident != MANIFEST_ID:
        raise PeError("RT_MANIFEST resource must have ID %d" % MANIFEST_ID)
    return leaves[0]


def read_manifest(path):
    data = Path(path).read_bytes() if not isinstance(path, (bytes, bytearray)) else path
    if len(data) < 0x40 or data[:2] != b"MZ":
        raise PeError("not an MZ/PE file")
    pe = _u32(data, 0x3C)
    if pe + 24 > len(data) or data[pe:pe + 4] != b"PE\0\0":
        raise PeError("missing PE signature")
    coff = pe + 4
    nsect = _u16(data, coff + 2)
    opt_size = _u16(data, coff + 16)
    opt = coff + 20
    magic = _u16(data, opt)
    if magic == 0x10B:
        dd_off = opt + 96
        nrva_off = opt + 92
    elif magic == 0x20B:
        dd_off = opt + 112
        nrva_off = opt + 108
    else:
        raise PeError("unknown optional-header magic %#x" % magic)
    nrva = _u32(data, nrva_off)
    if nrva <= 2 or dd_off + 3 * 8 > opt + opt_size:
        raise PeError("no resource data directory")
    res_rva, res_size = _u32(data, dd_off + 2 * 8), _u32(data, dd_off + 2 * 8 + 4)
    if not res_rva or not res_size:
        raise PeError("empty resource data directory")
    sec_off = opt + opt_size
    sections = []
    for i in range(nsect):
        p = sec_off + i * 40
        vsize, va, raw_size, raw_ptr = struct.unpack_from("<IIII", data, p + 8)
        sections.append((va, vsize, raw_size, raw_ptr))
    base = _rva_to_file(data, sections, res_rva)
    leaf = _find_manifest_entry(data, base, 0)
    if base + leaf + 16 > len(data):
        raise PeError("truncated manifest data entry")
    data_rva = _u32(data, base + leaf)
    size = _u32(data, base + leaf + 4)
    if size > len(data):
        raise PeError("manifest size %d exceeds file" % size)
    moff = _rva_to_file(data, sections, data_rva)
    if moff + size > len(data):
        raise PeError("manifest data exceeds file")
    return data[moff:moff + size]


def check(path, needle=NEEDLE):
    manifest = read_manifest(path)
    if needle not in manifest and needle.decode("ascii").encode("utf-16le") not in manifest:
        raise PeError("RT_MANIFEST ID 1 does not contain %s" % needle.decode("ascii"))
    return manifest


def main(argv=None):
    ap = argparse.ArgumentParser(description="check a PE executable's embedded application manifest")
    ap.add_argument("exe")
    a = ap.parse_args(argv)
    try:
        m = check(a.exe)
    except (OSError, PeError, struct.error) as e:
        print("FAIL %s: %s" % (a.exe, e))
        return 1
    print("OK %s: RT_MANIFEST ID 1, %d bytes, contains %s" % (a.exe, len(m), NEEDLE.decode("ascii")))
    return 0


if __name__ == "__main__":
    sys.exit(main())
