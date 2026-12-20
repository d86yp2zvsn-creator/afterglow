"""Tests for scripts/ci/pe_manifest_check.py."""
import os
import struct
import subprocess
import sys
import tempfile
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO, "scripts", "ci"))
import pe_manifest_check  # noqa: E402

MANIFEST = b'<assembly><dependency><dependentAssembly><assemblyIdentity name="Microsoft.Windows.Common-Controls"/></dependentAssembly></dependency></assembly>'


def make_pe(manifest=MANIFEST, type_id=24, resource_id=1, resources=None):
    if resources is None:
        resources = [(type_id, resource_id, 0x409, manifest)]
    grouped = []
    by_type = {}
    for tid, rid, lang, payload in resources:
        if tid not in by_type:
            by_type[tid] = []
            grouped.append((tid, by_type[tid]))
        ids = by_type[tid]
        match = next((item for item in ids if item[0] == rid), None)
        if match is None:
            match = (rid, [])
            ids.append(match)
        match[1].append((lang, payload))

    base = 0x200
    data_rva = 0x1000
    next_off = 0

    def alloc(size):
        nonlocal next_off
        off = next_off
        next_off += size
        return off

    root_off = alloc(16 + 8 * len(grouped))
    layout = []
    for tid, ids in grouped:
        toff = alloc(16 + 8 * len(ids))
        ilayout = []
        for rid, entries in ids:
            ioff = alloc(16 + 8 * len(entries))
            llayout = []
            for lang, payload in entries:
                doff = alloc(16)
                poff = alloc(len(payload))
                llayout.append((lang, doff, poff, payload))
            ilayout.append((rid, ioff, llayout))
        layout.append((tid, toff, ilayout))

    blob = bytearray(next_off)

    def directory(off, n):
        struct.pack_into("<IIHHHH", blob, off, 0, 0, 0, 0, 0, n)

    def entry(off, idx, name, child):
        struct.pack_into("<II", blob, off + 16 + idx * 8, name, child)

    directory(root_off, len(layout))
    for ti, (tid, toff, ilayout) in enumerate(layout):
        entry(root_off, ti, tid, 0x80000000 | toff)
        directory(toff, len(ilayout))
        for ii, (rid, ioff, llayout) in enumerate(ilayout):
            entry(toff, ii, rid, 0x80000000 | ioff)
            directory(ioff, len(llayout))
            for li, (lang, doff, poff, payload) in enumerate(llayout):
                entry(ioff, li, lang, doff)
                struct.pack_into("<IIII", blob, doff, data_rva + poff, len(payload), 0, 0)
                blob[poff:poff + len(payload)] = payload

    raw_size = max(0x400, (len(blob) + 0x1FF) & ~0x1FF)
    data = bytearray(base + raw_size)
    data[:2] = b"MZ"
    struct.pack_into("<I", data, 0x3C, 0x80)
    data[0x80:0x84] = b"PE\0\0"
    coff = 0x84
    struct.pack_into("<HHIIIHH", data, coff, 0x8664, 1, 0, 0, 0, 0xF0, 0x0022)
    opt = coff + 20
    struct.pack_into("<H", data, opt, 0x20B)
    struct.pack_into("<I", data, opt + 108, 16)
    struct.pack_into("<II", data, opt + 112 + 2 * 8, data_rva, len(blob))
    sec = opt + 0xF0
    data[sec:sec + 8] = b".rsrc\0\0\0"
    struct.pack_into("<IIII", data, sec + 8, len(blob), data_rva, raw_size, base)
    data[base:base + len(blob)] = blob
    return bytes(data)

class TestPeManifestCheck(unittest.TestCase):
    def test_good_manifest(self):
        self.assertEqual(pe_manifest_check.read_manifest(make_pe()), MANIFEST)
        with tempfile.NamedTemporaryFile(suffix=".exe", delete=False) as f:
            f.write(make_pe())
            path = f.name
        try:
            self.assertEqual(pe_manifest_check.main([path]), 0)
        finally:
            os.unlink(path)

    def test_missing_common_controls_fails(self):
        bad = make_pe(b"<assembly><description>no controls here</description></assembly>")
        with self.assertRaises(pe_manifest_check.PeError):
            pe_manifest_check.check(bad)

    def test_wrong_manifest_id_fails(self):
        with self.assertRaises(pe_manifest_check.PeError):
            pe_manifest_check.check(make_pe(resource_id=2))

    def test_wrong_resource_type_fails(self):
        with self.assertRaises(pe_manifest_check.PeError):
            pe_manifest_check.check(make_pe(type_id=3))

    def test_two_manifests_fails(self):
        two = [(24, 1, 0x409, MANIFEST), (24, 1, 0x40A, MANIFEST)]
        with self.assertRaisesRegex(pe_manifest_check.PeError, "exactly one RT_MANIFEST"):
            pe_manifest_check.check(make_pe(resources=two))

    def test_two_manifest_ids_fails(self):
        two = [(24, 1, 0x409, MANIFEST), (24, 2, 0x409, MANIFEST)]
        with self.assertRaisesRegex(pe_manifest_check.PeError, "exactly one RT_MANIFEST"):
            pe_manifest_check.check(make_pe(resources=two))

    def test_named_manifest_id_fails(self):
        named = [(24, 0x80001000, 0x409, MANIFEST)]
        with self.assertRaisesRegex(pe_manifest_check.PeError, "must have ID 1"):
            pe_manifest_check.check(make_pe(resources=named))

    def test_cli_failure_exit(self):
        with tempfile.NamedTemporaryFile(suffix=".exe", delete=False) as f:
            f.write(make_pe(b"<assembly/>"))
            path = f.name
        try:
            r = subprocess.run([sys.executable, os.path.join(REPO, "scripts", "ci", "pe_manifest_check.py"), path],
                               capture_output=True, text=True)
            self.assertEqual(r.returncode, 1)
            self.assertIn("FAIL", r.stdout)
        finally:
            os.unlink(path)


if __name__ == "__main__":
    unittest.main()
