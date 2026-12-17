"""lifter/seeds.py: when the asm entry scan runs (no game data)."""
import os
import sys
import unittest
from unittest import mock

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path[:0] = [os.path.join(REPO, d) for d in ("lifter", "third_party/a64-kit/lift", "third_party/a64-kit/hos",
                                                "third_party/a64-kit/tools")]
import seeds  # noqa: E402


class AsmEntriesOn(unittest.TestCase):
    def check(self, value, have_map, want):
        with mock.patch.dict(os.environ, {"AG_LIFT_ASM_ENTRIES": value}):
            self.assertEqual(seeds.asm_entries_on(have_map), want, (value, have_map))

    def test_default_follows_map(self):
        self.check("", False, True)
        self.check("", True, False)
        with mock.patch.dict(os.environ):
            os.environ.pop("AG_LIFT_ASM_ENTRIES", None)
            self.assertTrue(seeds.asm_entries_on(False))
            self.assertFalse(seeds.asm_entries_on(True))

    def test_variable_overrides(self):
        for v in ("0", "off", "no", " OFF "):
            self.check(v, False, False)
        for v in ("1", "on", "yes"):
            self.check(v, True, True)


if __name__ == "__main__":
    unittest.main()
