"""No COM access. Exercise real parsers and recovery with two simulated endpoints."""
import sys
from pathlib import Path
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent))
import hwlib as H
import run as R
from test_run import Board, Clock, MAC


class ConfigTests(unittest.TestCase):
    def setUp(self):
        clock = Clock()
        for module in (H, R):
            timer = patch.object(module, "time", clock)
            timer.start()
            self.addCleanup(timer.stop)
        self.a, self.b = Board(0), Board(1)
        self.a.other, self.b.other = self.b, self.a
        for board in (self.a, self.b):
            board.preset(can=500000)
            board.firmware = (0x22, 1)
            board.generation = 77 + board.i
        self.rig = R.Rig([H.Port(self.a), H.Port(self.b)], MAC, H.Results())

    def run_config(self):
        self.rig.run("can-config", cycles=2)

    def test_full_run_and_forced_same_apply(self):
        self.run_config()
        for board in (self.a, self.b):
            self.assertEqual(board.applies[:2], [board.initial.pack()] * 2)
            self.assertEqual(board.active, board.initial)
            self.assertEqual(board.cfg, board.initial)
            self.assertFalse(board.managing)
            self.assertNotIn(8, board.commands)
            self.assertEqual(board.stats[1] - board.stats[3], 100)
            self.assertEqual((board.stats[2], board.stats[6]), (34, 34))  # one no-ACK probe
        self.assertEqual(self.rig.log.records[-1].name, "can-config")

    def test_old_version_or_wrong_baseline(self):
        for fw, rate, listen in ((0, 500000, 0), (1, 250000, 0), (1, 500000, 1)):
            self.b.firmware = (0x22, fw)
            self.b.preset(can=rate, listen=listen)
            rig = R.Rig([H.Port(self.a), H.Port(self.b)], MAC, H.Results())
            with self.assertRaisesRegex(R.CheckFailed, "can-config"):
                rig.run("can-config")
            self.assertFalse(self.a.applies or self.b.applies)

    def test_error_during_apply_not_hidden_by_new_baseline(self):
        write = self.a.write

        def disturb(raw):
            if raw[9] == H.CMD_APPLY:
                self.b.stats[8] += 1
            return write(raw)
        with patch.object(self.a, "write", disturb), self.assertRaisesRegex(R.CheckFailed, "format_error"):
            self.run_config()

    def test_paused_frame_leaked_on_leave(self):
        write = self.a.write

        def leak(raw):
            n = write(raw)
            if raw[9] == H.CMD_LEAVE and self.b.stats[0] > 33:
                self.a.rx += H.encode_frame(33, 0, H.CanFrame(0x302, b"old").encode_body())
            return n
        with patch.object(self.a, "write", leak), self.assertRaisesRegex(R.CheckFailed, "旧业务"):
            self.run_config()

    def test_failed_controller_ack(self):
        can = self.b.can

        def missing(frame):
            if self.a.managing:
                self.b.rx += H.encode_frame(34, frame.seq, bytes([1]))
            else:
                can(frame)
        with patch.object(self.b, "can", missing), self.assertRaisesRegex(R.CheckFailed, "未应答"):
            self.run_config()

    def test_unexpected_bus_off_while_changing_speed(self):
        write = self.a.write

        def disturb(raw):
            n = write(raw)
            if raw[9] == H.CMD_LEAVE and self.a.active.can == 250000:
                self.b.stats[9] += 1
            return n
        with patch.object(self.a, "write", disturb), self.assertRaisesRegex(R.CheckFailed, "bus_off"):
            self.run_config()
        self.assertEqual(self.a.active, self.a.initial)
        self.assertEqual(self.b.active, self.b.initial)

    def test_changed_rate_only_transient_format_error(self):
        write = self.a.write

        def transition(raw):
            previous = self.a.active.can
            n = write(raw)
            if previous != self.a.active.can:
                self.b.stats[8] += 4
            return n
        with patch.object(self.a, "write", transition):
            self.run_config()
        self.assertEqual(self.b.stats[8], 41)

    def test_saved_m05_with_m06_still_active_must_fail_and_restore(self):
        write = self.a.write

        def ignore_m05(raw):
            previous = self.a.active
            n = write(raw)
            if raw[9] == H.CMD_LEAVE and self.a.cfg.mode == 5:
                self.a.active = previous
            return n

        with patch.object(self.a, "write", ignore_m05), self.assertRaisesRegex(R.CheckFailed, "回执"):
            self.run_config()
        for board in self.a, self.b:
            self.assertEqual((board.cfg, board.active), (board.initial, board.initial))

    def test_m05_failure_requires_ack_error_and_no_queries_to_m05(self):
        send, write = self.b.can, self.a.write

        def unrelated_failure(frame):
            send(frame)
            if self.a.active.mode == 5:
                self.b.stats[6] -= 1
                self.b.stats[7] += 1

        def guarded(raw):
            if self.a.active.mode == 5:
                self.assertNotIn(raw[9], (H.TYPE_CAN_STATS, H.TYPE_CAN_FRAME))
            return write(raw)

        with patch.object(self.a, "write", guarded), patch.object(self.b, "can", unrelated_failure), \
                self.assertRaisesRegex(R.CheckFailed, "bit_error"):
            self.run_config()
        self.assertEqual(self.a.active, self.a.initial)
        self.assertEqual(self.b.active, self.b.initial)

    def test_m05_gets_no_can_queries_and_recovers_on_interruption(self):
        write = self.a.write

        def interrupt(raw):
            n = write(raw)
            if self.a.active.mode == 5:
                self.assertNotEqual(raw[9], H.TYPE_CAN_STATS)
                if raw[9] == H.CMD_LEAVE:
                    raise KeyboardInterrupt
            return n
        with patch.object(self.a, "write", interrupt), self.assertRaises(KeyboardInterrupt):
            self.run_config()
        self.assertEqual(self.a.active, self.a.initial)
        self.assertEqual(self.b.active, self.b.initial)
