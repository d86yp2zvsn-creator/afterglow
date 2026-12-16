"""Desk wiring tests for virtual-pool mirror page-table redirection (RX_VK_MIRROR_TABLE) and unmirrored/refused
writeback tracking in gpu/vk/vk_memory.cpp.

    python -m unittest tests.test_vmap_mirror_wb
"""
import os
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MEMORY = os.path.join(REPO, "gpu", "vk", "vk_memory.cpp")


def read(path):
    with open(path, encoding="utf-8") as f:
        return f.read()


def block_of(src, header):
    at = src.find(header)
    assert at != -1, f"missing {header}"
    end = src.find("\n}\n", at)
    assert end != -1, f"unclosed {header}"
    return src[at:end + 3]


class VmapMirrorAndDirectWritebackWiring(unittest.TestCase):
    def setUp(self):
        self.src = read(MEMORY)

    def test_pool_tracks_mirror_address_and_selects_it_when_mirror_on(self):
        self.assertIn("VkDeviceAddress mirror_address = 0;", self.src)
        self.assertIn('getenv("RX_VK_MIRROR_TABLE")', self.src)
        helper = block_of(self.src, "VkDeviceAddress pool_table_address(const Pool& p)")
        self.assertIn("mirror_table_on() && p.mstate == Pool::MIRROR_ON && p.mirror_address ? p.mirror_address : p.address", helper)

    def test_vmap_sync_and_initial_table_populate_use_pool_table_address(self):
        vmap = block_of(self.src, "void sync_vmap_pages_locked()")
        self.assertIn("pool_table_address(*p)", vmap)
        self.assertNotIn("p->address + (g - p->lo)", vmap)
        init = block_of(self.src, "uint64_t memory_guest_pages()")
        self.assertIn("pool_table_address(kv.second)", init)
        wrap = block_of(self.src, "void sync_vmap_pages()")
        self.assertIn("par_active.load(", wrap)

    def test_mirror_make_free_and_evict_bump_guest_pools_gen(self):
        mmake = block_of(self.src, "bool mirror_make(Pool& pool) {")
        self.assertIn("p->mirror_address = ma;", mmake)
        self.assertGreater(mmake.find("guest_pools_gen.fetch_add(1"), mmake.find("p->mstate = Pool::MIRROR_ON;"))
        mfree = block_of(self.src, "void mirror_free(Pool& p)")
        self.assertIn("p.mirror_address = 0", mfree)
        self.assertIn("guest_pools_gen.fetch_add(1", mfree)
        evict = block_of(self.src, "void imports_give_back()")
        self.assertIn("guest_pools_gen.fetch_add(1", evict)

    def test_all_direct_written_binds_note_wb_pages_only_when_written_and_recording(self):
        bind = block_of(self.src, "BufferRef gpu_buffer_bind_kind(")
        self.assertIn("if (!written || !mirror_upload || (!always && !mirror_table_on())) return;", bind)
        self.assertIn("if ((always || !p->device_only) && size <= (1u << 20))", bind)
        # Helper definition + 3 direct-buffer return sites (mode 2 refuse, unmirrored/refused, mirror not yet on)
        self.assertEqual(bind.count("note_direct_write"), 4)
        refused_branch = bind.find("if (!mirror_on() || !mirror_upload || p->mstate == Pool::MIRROR_REFUSED) {")
        self.assertNotEqual(refused_branch, -1)
        refused_ret = bind.find("return remember({p->buffer, off, size, 0}, p);", refused_branch)
        self.assertIn("note_direct_write(false);", bind[refused_branch:refused_ret])


if __name__ == "__main__":
    unittest.main()
