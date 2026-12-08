"""RX_VK_EVENT_SIGNAL_NO_BARRIER at the desk, no game and no C++ build: the decision header's truth table
(gpu/vk/vk_barrier_rules.h), its parser, and that vk_replay.cpp's NOP_SIGNAL_EVENT keeps end_pass + full_barrier
inside that decision (and keeps them for a dump).

    python -m unittest tests.test_barrier_rules
"""
import os
import re
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HEADER = os.path.join(REPO, "gpu", "vk", "vk_barrier_rules.h")
REPLAY = os.path.join(REPO, "gpu", "vk", "vk_replay.cpp")


def read(path):
    with open(path, encoding="utf-8") as f:
        return f.read()


class BarrierRules(unittest.TestCase):
    def setUp(self):
        self.header = read(HEADER)
        self.replay = read(REPLAY)

    def test_truth_table(self):
        m = re.search(r"kEventSignalNeedsBarrier\s*\[2\]\[2\]\s*=\s*\{(.*?)\};", self.header, re.S)
        self.assertIsNotNone(m, "the table is gone")
        v = [x == "true" for x in re.findall(r"\b(true|false)\b", m.group(1))]
        self.assertEqual(len(v), 4, "the table is not 2x2")
        # row-major: [event_gpu][RX_VK_EVENT_SIGNAL_NO_BARRIER on]
        self.assertEqual(v, [True, False, True, True])
        # default (knob off) always keeps the barrier; the GPU's write always keeps it
        for event_gpu in (False, True):
            self.assertTrue(v[2 * int(event_gpu)])

    def test_function_indexes_the_table(self):
        m = re.search(r"event_signal_needs_barrier\s*\(bool[^)]*\)\s*\{(.*?)\}", self.header, re.S)
        self.assertIsNotNone(m, "event_signal_needs_barrier is gone")
        body = m.group(1)
        self.assertIn("event_gpu ? 1 : 0", body)
        self.assertIn("no_barrier_on ? 1 : 0", body)

    def test_parser_is_atoi_nonzero(self):
        m = re.search(r"event_signal_no_barrier_on\s*\(const char\* value\)\s*\{(.*?)\}", self.header, re.S)
        self.assertIsNotNone(m, "the parser is gone")
        self.assertIn("std::atoi(value) != 0", m.group(1))

    def test_signal_path_gates_the_barrier(self):
        m = re.search(r"case NOP_SIGNAL_EVENT:\s*\{.*?(?=\n\s*case NOP_WAIT_EVENT:)", self.replay, re.S)
        self.assertIsNotNone(m, "the signal's case is gone")
        block = m.group(0)
        self.assertIn('#include "vk_barrier_rules.h"', self.replay)
        self.assertIn('getenv("RX_VK_EVENT_SIGNAL_NO_BARRIER")', self.replay)
        self.assertIn("event_gpu = event_gpu_on()", block)
        decision = block.find("event_signal_needs_barrier(event_gpu, event_signal_no_barrier())")
        self.assertGreaterEqual(decision, 0, "the decision is not in the signal's path")
        self.assertIn("dump_on()", block[decision:decision + 200], "a dump would lose its pass break")
        after = block[decision:]
        self.assertLess(after.find("end_pass(cmd)"), after.find("full_barrier(cmd)"), "the barrier's place changed")
        self.assertLess(after.find("full_barrier(cmd)"), after.find("if (event_gpu) gpu_write"), "the write came before the guard")
        self.assertIn("else host->gpu_write(e.gpu, &v, 4);", block)


if __name__ == "__main__":
    unittest.main()
