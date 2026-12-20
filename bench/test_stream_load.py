"""Offline stream-load regression, using simulated clocks and USB byte streams."""

from pathlib import Path
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent))
import hwlib as H
import run as R
import stream_load as S
from test_run import Board, Clock, MAC


class Echo(Board):
    def __init__(self, index, clock):
        super().__init__(index)
        self.clock = clock
        self.total = 0
        self.fault = ""
        self.tail_at = None

    def write(self, data):
        if data.startswith(H.MAGIC):
            return super().write(data)
        assert H.MAGIC[:1] not in data
        self.total += len(data)
        if self.fault == "slow_host":
            self.clock.sleep(0.03)
        if self.fault == "corrupt" and self.total == 1800:
            data = bytes([data[0] ^ 1]) + data[1:]
        if self.fault == "missing" and self.total == 80000:
            self.rx.extend(data[:-1])
            return len(data)
        if self.fault == "extra" and self.total == 80000:
            self.tail_at = self.clock.now + 0.2
        return super().write(data)

    @property
    def in_waiting(self):
        if self.tail_at and self.clock.now >= self.tail_at:
            self.tail_at = None
            self.rx.append(0)
        if self.fault == "slow_echo" and self.total == 80000:
            self.clock.sleep(0.12)
            self.fault = ""
        return super().in_waiting

    def snapshot(self):
        data = bytearray(super().snapshot())
        if self.fault == "dropped" and self.total:
            data[52 + 32] += 1
        return bytes(data)


class StreamTests(unittest.TestCase):
    def setUp(self):
        self.clock = Clock()
        for module in (H, R, S):
            timer = patch.object(module, "time", self.clock)
            timer.start()
            self.addCleanup(timer.stop)
        self.a, self.b = Echo(0, self.clock), Echo(1, self.clock)
        self.a.other, self.b.other = self.b, self.a
        self.rig = R.Rig([H.Port(self.a), H.Port(self.b)], MAC, H.Results())

    def exercise(self, wireless=False):
        try:
            self.rig.run("radio-load" if wireless else "uart-load", seconds=1)
        finally:
            for dev in (self.a, self.b):
                self.assertEqual(dev.active, dev.initial)
                self.assertNotIn(8, dev.commands)

    def test_m05_both_boards_and_coarse_timer(self):
        self.a.preset(reliable=0)
        # Approximate an old Windows sleep quantum, including the final wait.
        with patch.object(self.clock, "sleep", side_effect=lambda n: Clock.sleep(self.clock, max(n, 1/64))):
            self.exercise()
        self.assertEqual((self.a.total, self.b.total), (80000, 80000))
        for dev in (self.a, self.b):
            c = H.C3Config.from_bytes(dev.applies[0])
            self.assertEqual((c.mode, c.baud, c.packet, c.bits, c.stop, c.parity), (5, 921600, 0, 8, 1, 0))
            self.assertEqual(c.reliable, 1)

    def test_m03_a_only_checks_actual_rate_twice(self):
        with patch.object(self.rig, "check_profiles", wraps=self.rig.check_profiles) as verify:
            self.exercise(True)
            self.assertEqual(verify.call_count, 2)
            verify.assert_called_with(1)
        self.assertEqual((self.a.total, self.b.total), (10000, 0))
        for i, dev in enumerate((self.a, self.b)):
            c = H.C3Config.from_bytes(dev.applies[0])
            self.assertEqual((c.mode, c.baud, c.radio, c.usb_end, c.reliable), (3, 115200, 1, 1-i, 1))

    def test_duration_rejected_before_writes(self):
        for value in (0, 601, 1.5, True):
            with self.assertRaises(ValueError):
                S.run_stream_load(self.rig, value)
        self.assertFalse(self.a.commands or self.b.commands)

    def test_corrupt_offset_and_rollback(self):
        self.a.preset(reliable=0)
        self.a.fault = "corrupt"
        with self.assertRaisesRegex(RuntimeError, "字节偏移 900"):
            self.exercise()
        self.assertEqual(H.C3Config.from_bytes(self.a.applies[0]).reliable, 1)
        self.assertFalse(self.b.applies)

    def test_delayed_extra_byte(self):
        self.a.fault = "extra"
        with self.assertRaisesRegex(RuntimeError, "字节偏移 80000"):
            self.exercise()

    def test_missing_tail_byte(self):
        self.a.fault = "missing"
        with self.assertRaisesRegex(TimeoutError, "缺失字节偏移 79999"):
            self.exercise()

    def test_host_cannot_keep_pace(self):
        self.a.fault = "slow_host"
        with self.assertRaisesRegex(TimeoutError, "主机发送超时"):
            self.exercise()

    def test_late_but_correct_echo_is_not_full_rate(self):
        self.a.fault = "slow_echo"
        with self.assertRaisesRegex(RuntimeError, "回环吞吐不足"):
            self.exercise()

    def test_drop_counter_delta_fails_clean_echo(self):
        self.a.fault = "dropped"
        with self.assertRaisesRegex(RuntimeError, "丢弃"):
            self.exercise()


if __name__ == "__main__":
    unittest.main(verbosity=2)
