"""Virtual clocks and USB streams only. These tests do not open a COM port."""

from pathlib import Path
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent))
import can_load as L
import hwlib as H
import run as R
from test_run import Board, Clock, MAC


class LoadTests(unittest.TestCase):
    def setUp(self):
        self.clock = Clock()
        self.clock.perf_counter = self.clock.monotonic
        for module in (L, H, R):
            timer = patch.object(module, "time", self.clock)
            timer.start()
            self.addCleanup(timer.stop)
        self.a, self.b = Board(0), Board(1)
        self.a.other, self.b.other = self.b, self.a
        self.rig = R.Rig([H.Port(self.a), H.Port(self.b)], MAC, H.Results())
        self.rig.prepare("can")
        self.addCleanup(self.restore)

    def restore(self):
        self.rig.restore()
        for board in (self.a, self.b):
            self.assertEqual(board.active, board.initial)
            self.assertNotIn(8, board.commands)

    def test_both_directions_timing_counters_and_wraparound(self):
        issued = []
        origin = Board.can

        def trace(board, frame):
            issued.append((board.i, frame.seq, self.clock.monotonic()))
            self.assertEqual(board.active.can, 500000)
            self.assertFalse(board.active.listen)
            origin(board, frame)
            board.stats[0] &= 0xffffffff

        self.a.stats[0] = 0xfffffff0
        with patch.object(Board, "can", trace):
            L.run_can_load(self.rig, 1)
        self.assertEqual(len(issued), 200)
        for i, (side, ticket, when) in enumerate(issued):
            self.assertEqual((side, ticket), (i % 2, i + 1))
            self.assertAlmostEqual(when - issued[0][2], i * 0.005)
        self.assertEqual([L._ticket(i, 32767) for i in (0, 1)], [1, 2])
        stats, host, result = self.rig.log.records[-3:]
        self.assertEqual(result.status, "PASS")
        self.assertIsNone(host.fields["missed_slot"])
        for label in "AB":
            self.assertEqual(len(stats.fields[label]), 16)
            self.assertEqual(stats.fields[label]["submitted"], 100)
            self.assertEqual(host.fields[label]["host_fps"], 100)

    def test_oversleep_is_not_replayed(self):
        original = self.clock.sleep

        def oversleep(duration):
            original(duration + 0.02 if self.a.stats[0] > 33 else duration)

        with patch.object(self.clock, "sleep", oversleep), self.assertRaisesRegex(RuntimeError, "调度超时"):
            L.run_can_load(self.rig, 1)
        self.assertEqual((self.a.stats[0], self.b.stats[0]), (34, 33))
        self.assertEqual(self.rig.log.records[-1].fields["missed_slot"], 1)

    def test_precise_host_spins_without_changing_the_5ms_limit(self):
        with patch.object(L, "_boost_host_priority", return_value=({}, None)), \
                patch.object(L, "_spin_until", wraps=L._spin_until) as spin:
            L.run_can_load(self.rig, 1, precise_host=True)
        self.assertGreater(spin.call_count, 0)
        host = self.rig.log.records[-2]
        self.assertEqual(host.fields["missed_slot"], None)
        self.assertTrue(host.fields["precise_host"])
        self.assertEqual((self.a.stats[0], self.b.stats[0]), (133, 133))
        for label in "AB":
            self.assertEqual(host.fields[label]["sent"], 100)
            self.assertEqual(host.fields[label]["received"], 100)

    def test_slow_write_is_not_replayed(self):
        original = self.a.can

        def stall(frame):
            original(frame)
            self.clock.sleep(0.01)

        with patch.object(self.a, "can", stall), self.assertRaisesRegex(RuntimeError, "调度超时"):
            L.run_can_load(self.rig, 1)
        self.assertEqual((self.a.stats[0], self.b.stats[0]), (34, 33))

    def test_precise_tail_rejects_duplicate_receipt_after_stats(self):
        counters = self.rig.counters
        deadline = None

        def mark_tail():
            nonlocal deadline
            result = counters()
            if self.b.stats[0] == 133:
                deadline = self.clock.now + 0.05
            return result

        def advance(end):
            nonlocal deadline
            if deadline is not None and end >= deadline:
                self.a.rx += H.encode_frame(H.TYPE_CAN_RESULT, 199, b"\x00")
                deadline = None
            self.clock.now = max(self.clock.now, end)

        with patch.object(self.rig, "counters", mark_tail), \
                patch.object(self.clock, "sleep", lambda dt: advance(self.clock.now + dt)), \
                patch.object(self.clock, "spin_until", advance), \
                patch.object(L, "_boost_host_priority", return_value=({}, None)), \
                self.assertRaisesRegex(RuntimeError, "回执异常"):
            L.run_can_load(self.rig, 1, precise_host=True)

    def test_restore_does_not_hide_data_read_during_last_stats(self):
        rig = R.Rig([H.Port(self.a), H.Port(self.b)], MAC, H.Results())
        original = rig.counters

        def late_frame():
            if rig.log.records[-1].name == "M06 每端每 10 ms 一帧":
                self.a.rx += H.encode_frame(H.TYPE_CAN_FRAME, 0, L._frame(1, 99).encode_body())
            return original()

        with patch.object(rig, "counters", late_frame), self.assertRaisesRegex(R.CheckFailed, "恢复前"):
            rig.run("can-load", 1)
        self.assertEqual((self.a.active, self.b.active), (self.a.initial, self.b.initial))

    def test_duplicate_receipt_fails(self):
        original = self.a.can

        def duplicate(frame):
            original(frame)
            self.a.rx += H.encode_frame(34, frame.seq, b"\x00")

        with patch.object(self.a, "can", duplicate), self.assertRaisesRegex(RuntimeError, "回执异常"):
            L.run_can_load(self.rig, 1)

    def test_missing_last_data_frame_fails_even_when_counts_agree(self):
        original = self.b.can

        def lose_last(frame):
            original(frame)
            if frame.seq == 200:
                del self.a.rx[-len(H.encode_frame(33, 0, frame.body)):]

        with patch.object(self.b, "can", lose_last), self.assertRaisesRegex(RuntimeError, "数量异常"):
            L.run_can_load(self.rig, 1)

    def test_out_of_order_payload_is_not_accepted(self):
        original = self.a.can

        def misorder(frame):
            original(H.Frame(frame.type, frame.seq, L._frame(0, 15).encode_body()))

        with patch.object(self.a, "can", misorder), self.assertRaisesRegex(RuntimeError, "接收异常"):
            L.run_can_load(self.rig, 1)

    def test_error_counter_rejects_clean_payloads(self):
        original = self.b.can

        def arb_lost(frame):
            original(frame)
            self.b.stats[10] += 1

        with patch.object(self.b, "can", arb_lost), self.assertRaisesRegex(RuntimeError, "arbitration_lost"):
            L.run_can_load(self.rig, 1)

    def test_duration_validated_before_changing_settings(self):
        for invalid in (-1, 0, 601, 1.1, True, None):
            with self.assertRaises(ValueError):
                L.run_can_load(self.rig, invalid)
        self.assertFalse(self.a.applies or self.b.applies)


if __name__ == "__main__":
    unittest.main()
