"""No device enumeration. Exercise the CLI via simulated USB byte streams."""
import sys
import struct
from dataclasses import replace
from pathlib import Path
from types import SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent))
import hwlib as H
import run as R
from test_hwlib import make_snapshot_raw


MAC = ("02:10:20:30:40:51", "02:10:20:30:40:52")


class Clock:
    now = 0.0

    def monotonic(self):
        return self.now

    time = monotonic
    perf_counter = monotonic

    def sleep(self, duration):
        self.now += duration

    def spin_until(self, deadline):
        self.now = max(self.now, deadline)


class Board:
    """Host-only fake. Saved fields take effect on LEAVE, not on APPLY."""

    def __init__(self, i):
        self.i = i
        self.mac = MAC[i]
        self.firmware = (0x22, 0)
        self.history_flags = 1
        self.cfg = H.C3Config(mode=6, name="node" + str(i), can=(250000, 100000)[i])
        self.initial = self.cfg
        self.active = self.cfg
        self.generation = 0
        self.rx = bytearray()
        self.commands = []
        self.applies = []
        self.started = []
        self.managing = False
        self.stats = [33] * 16  # Historical counters intentionally nonzero.
        self.payload_bytes = 0
        self.freeze = self.lost_reply = self.unplug = False

    def preset(self, **changes):
        self.cfg = self.initial = self.active = replace(self.cfg, **changes)

    @property
    def in_waiting(self):
        return len(self.rx)

    def read(self, n):
        n = min(n, 31)
        data = self.rx[:n]
        del self.rx[:n]
        return data

    def snapshot(self):
        flags = 0xE1 if self.active.mode == 3 else 0xA0
        raw = bytearray(make_snapshot_raw(self.cfg, mac=self.mac, peer=self.other.mac, flags=flags,
                                          rx=(10 + self.payload_bytes) & 0xffffffff,
                                          tx=(20 + self.payload_bytes) & 0xffffffff,
                                          generation=self.generation))
        raw[70:72] = bytes(self.firmware)
        return bytes(raw)

    def rate(self):
        if self.active.mode in (5, 6):
            return bytes([0, 0, 0, self.cfg.radio])
        selected = self.active.radio or 1
        return bytes([selected, selected, 1, self.cfg.radio])

    def can(self, f):
        try:
            H.decode_can_body(f.body)
        except ValueError:
            self.stats[14] += 1
            return
        if self.active.listen:
            status = 2
            self.stats[5] += 1
        else:
            status = int(self.other.active.mode != 6 or self.other.active.listen)
            self.stats[0] += 1
            self.stats[status + 1] += 1
            self.stats[6] += status
            if status and self.other.active.mode == 6:
                # A two-node listen-only bus has no ACK source. The sender
                # fails and its error flag corrupts the frame for the listener.
                self.other.stats[8] += 1
            elif not status and not self.other.managing:
                self.other.stats[3] += 1
                self.other.rx += H.encode_frame(33, 0, f.body)
        self.rx += H.encode_frame(34, f.seq, bytes([status]))

    def echo(self, raw, payload_size):
        self.rx += raw
        self.payload_bytes += payload_size * (2 if self.active.mode == 5 else 1)
        return len(raw)

    def write(self, raw):
        if self.unplug:
            raise OSError("simulated disconnect")
        if not raw.startswith(H.MAGIC):
            return self.echo(raw, len(raw))
        if len(raw) > 18 and raw[9] == H.TYPE_CAN_STATS:
            for offset in range(0, len(raw), 18):
                self.write(raw[offset:offset+18])
            return len(raw)
        f = H.decode_frame(raw)
        op = f.type
        if 2 <= op <= 16:
            assert f.body[:16] == H.GATE
            body = f.body[16:]
            if (op == 3 and len(body) != 52) or op == 11:
                assert body[:8] == self.snapshot()[38:40] + self.other.snapshot()[52:58]
                body = body[8:]
            f = H.Frame(op, f.seq, body)
        self.commands.append(op)
        result = b""
        if op == 32:
            return self.echo(raw, len(f.body))
        if op == 33:
            self.can(f)
            return len(raw)
        if op == 35:
            self.rx += H.encode_frame(35, f.seq, struct.pack("<16I", *self.stats))
            return len(raw)
        if op == 1:
            if f.body != H.GATE:
                raise AssertionError("bad gate")
            self.managing = True
        elif op == 2:
            result = self.snapshot()
            if self.active.mode == self.other.active.mode == 3:
                result += self.other.snapshot()
        elif op == 3:
            self.applies.append(f.body)
            assert len(f.body) in (52, 104)
            assert all(part[38:40] == b"\x00\x00"
                       for part in (f.body[:52], f.body[-52:]))
            self.cfg = H.C3Config.from_bytes(f.body[:52])
            if len(f.body) == 104:
                self.other.cfg = H.C3Config.from_bytes(f.body[52:])
            if self.lost_reply:
                self.lost_reply = False
                return len(raw)
        elif op == 4:
            self.managing = False
            if not self.freeze or self.cfg.mode != 3:
                self.active = self.cfg
            if self.other.active.mode == 3 and not self.other.freeze:
                self.other.active = self.other.cfg
        elif op == 11:
            self.started.append((self.active.radio, self.other.active.radio))
        elif op == 14:
            result = struct.pack("<Bb2x10I", 2, -55, 4500, 4500, 0, 0, 0, 2, 4, 9000, 450000, 0)
        elif op == 15:
            result = self.rate()
            if self.active.mode == self.other.active.mode == 3:
                result += self.other.rate()
        elif op == H.CMD_HISTORY:
            remote, kind, before = struct.unpack("<BBI", f.body)
            if self.firmware < (0x21, 0) or remote or before or kind not in H.HISTORY_KINDS:
                raise AssertionError("unexpected history request")
            life = kind == H.HISTORY_LIFETIME
            result = struct.pack("<BBBBI", 1, kind, int(life), self.history_flags, 0)
            if life:
                result += struct.pack("<4xI4xIQ136x", 10 + self.i, 3, (1 << 33) + self.i)
        elif op != 12:
            raise AssertionError(f"unexpected command {op}")
        self.rx += H.encode_frame(op | 128, f.seq, b"\x00" + result)
        return len(raw)


class RigTests(unittest.TestCase):
    def setUp(self):
        clock = Clock()
        for module in (H, R):
            patcher = patch.object(module, "time", clock)
            patcher.start()
            self.addCleanup(patcher.stop)
        self.a, self.b = Board(0), Board(1)
        self.a.other, self.b.other = self.b, self.a
        self.rig = R.Rig([H.Port(self.a), H.Port(self.b)], MAC, H.Results())

    def assert_restored(self):
        for board in (self.a, self.b):
            self.assertEqual(board.cfg.pack(), board.initial.pack())
            self.assertEqual(board.active, board.initial)
            self.assertNotIn(8, board.commands)

    def test_exact_identity_before_open(self):
        a, b = [SimpleNamespace(vid=0x303A, pid=0x1001, device="port" + str(i), serial_number=m)
                for i, m in enumerate(MAC)]
        self.assertEqual(R.devices_for(MAC, [b, a]), ["port0", "port1"])
        for invalid in ([a], [a, a, b], [b, b]):
            with self.assertRaises(R.CheckFailed):
                R.devices_for(MAC, invalid)
        for invalid in ("01:12:23:34:45:56", "00:00:00:00:00:00", "1234"):
            with self.assertRaises(ValueError):
                R.normalize_mac(invalid)

    def test_no_mutation_if_second_board_fails_preflight(self):
        self.b.mac = "02:10:20:30:40:53"
        with self.assertRaisesRegex(R.CheckFailed, "身份"):
            self.rig.run("can")
        self.assertFalse(self.a.applies or self.b.applies)
        self.assert_restored()

    def test_nonzero_generation_passes_apply_and_restore_without_metadata(self):
        self.a.generation, self.b.generation = 0x1234, 0xFFFF
        self.rig.run("can")
        self.assert_restored()
        self.assertEqual((self.a.generation, self.b.generation), (0x1234, 0xFFFF))
        for board in (self.a, self.b):
            self.assertTrue(board.applies)
            self.assertTrue(all(len(payload) == 52 for payload in board.applies))
            self.assertTrue(all(payload[38:40] == b"\x00\x00" for payload in board.applies))

    def test_same_mac_generation_change_blocks_apply_even_if_config_matches(self):
        self.a.generation = 0x1234
        self.rig.prepare("can")
        self.a.generation = 0x1235
        with self.assertRaisesRegex(R.CheckFailed, r"A 绑定代次发生变化"):
            self.rig.apply(0, replace(self.rig.current[0], can=800000))
        self.assertFalse(self.a.applies or self.b.applies)
        self.assertEqual(self.a.cfg, self.a.initial)

    def test_dual_read_checks_generation_by_physical_mac_in_both_directions(self):
        self.a.generation, self.b.generation = 0x1234, 0xABCD
        self.rig.prepare("can")
        raw_a, raw_b = self.a.snapshot(), self.b.snapshot()
        with patch.object(self.rig.ports[0], "command", return_value=raw_a + raw_b):
            self.assertEqual(self.rig.read(0).remote.generation, 0xABCD)
        with patch.object(self.rig.ports[1], "command", return_value=raw_b + raw_a):
            self.assertEqual(self.rig.read(1).remote.generation, 0x1234)

        bad_b = bytearray(raw_b)
        struct.pack_into("<H", bad_b, 38, 0xABCE)
        with patch.object(self.rig.ports[0], "command", return_value=raw_a + bytes(bad_b)), \
                self.assertRaisesRegex(R.CheckFailed, r"B 绑定代次发生变化"):
            self.rig.read(0)

        bad_a = bytearray(raw_a)
        struct.pack_into("<H", bad_a, 38, 0x1235)
        with patch.object(self.rig.ports[1], "command", return_value=raw_b + bytes(bad_a)), \
                self.assertRaisesRegex(R.CheckFailed, r"A 绑定代次发生变化"):
            self.rig.read(1)
        with patch.object(self.rig.ports[0], "command", return_value=bytes(bad_a)), \
                self.assertRaisesRegex(R.CheckFailed, r"A 绑定代次发生变化"):
            self.rig.read(0)
        self.assertFalse(self.a.applies or self.b.applies)

    def test_generation_change_blocks_recovery_but_other_board_is_restored(self):
        self.a.generation, self.b.generation = 0x1234, 0x2345
        self.rig.prepare("can")
        target_a = replace(self.a.cfg, can=800000)
        target_b = replace(self.b.cfg, can=500000)
        self.rig.apply(0, target_a)
        self.rig.apply(1, target_b)
        a_writes, b_writes = len(self.a.applies), len(self.b.applies)
        self.a.generation = 0x1235
        with self.assertRaisesRegex(R.CheckFailed, r"A 恢复失败.*绑定代次发生变化"):
            self.rig.restore()
        self.assertEqual(len(self.a.applies), a_writes)
        self.assertEqual(self.a.cfg, target_a)
        self.assertEqual((self.b.cfg, self.b.active), (self.b.initial, self.b.initial))
        self.assertEqual(len(self.b.applies), b_writes + 1)
        self.assertEqual(self.b.generation, 0x2345)

    def test_unwritten_generation_change_fails_final_review_without_writes(self):
        self.a.generation = 0x0102
        self.rig.prepare("can")
        self.a.generation = 0x0103
        with self.assertRaisesRegex(R.CheckFailed, r"A 结束复核失败.*绑定代次发生变化"):
            self.rig.restore()
        self.assertFalse(self.a.applies or self.b.applies)
        self.assertEqual(self.a.cfg, self.a.initial)

    def test_generation_split_still_rejects_noncanonical_name_tail(self):
        self.rig.prepare("can")
        bad = bytearray(self.a.snapshot())
        bad[23] = 0x41  # After the name terminator; only bytes 38..39 are metadata.
        with patch.object(self.rig.ports[0], "command", return_value=bytes(bad)), \
                self.assertRaisesRegex(R.CheckFailed, "参数无法无损重编码"):
            self.rig.read(0)
        self.assertFalse(self.a.applies or self.b.applies)

    def test_220_still_verifies_rate_and_queued_stats(self):
        for board in (self.a, self.b):
            board.firmware = (0x22, 0)
        with patch.object(self.rig, "stats_burst", wraps=self.rig.stats_burst) as burst:
            self.rig.run("can")
            burst.assert_called_once_with()
        for board in (self.a, self.b):
            self.assertIn(H.CMD_RATE, board.commands)
            self.assertNotIn(H.CMD_HISTORY, board.commands)
        self.assert_restored()

    def test_preflight_rejects_incompatible_versions(self):
        for fw in ((0x20, 4), (0x20, 5), (0x21, 0), (0x23, 0), (0x30, 6)):
            self.a.firmware = fw
            with self.subTest(fw=fw), self.assertRaisesRegex(R.CheckFailed, "固件版本"):
                self.rig.run("radio")
            self.assertFalse(self.a.applies or self.b.applies)

    def test_apply_persisted_with_lost_reply(self):
        self.a.lost_reply = True
        with self.assertRaises(TimeoutError):
            self.rig.run("can")
        self.assertEqual((len(self.a.applies), len(self.b.applies)), (2, 0))
        self.assert_restored()

    def test_recovery_still_attempts_other_board(self):
        self.rig.prepare("can")
        for i, board in enumerate((self.a, self.b)):
            self.rig.apply(i, replace(board.cfg, can=800000))
        self.a.unplug = True
        with self.assertRaisesRegex(R.CheckFailed, "A 恢复失败"):
            self.rig.restore()
        self.assertEqual(self.b.cfg, self.b.initial)
        self.assertEqual(len(self.b.applies), 2)

    def test_stale_external_config_is_not_replaced(self):
        self.rig.prepare("can")
        self.rig.apply(0, replace(self.a.cfg, can=800000))
        self.rig.apply(0, replace(self.a.cfg, can=500000))
        # Even a previously tested rate is a surprise after the second ACK.
        self.a.cfg = replace(self.a.cfg, can=800000)
        with self.assertRaisesRegex(R.CheckFailed, "外部配置"):
            self.rig.restore()
        self.assertEqual(len(self.a.applies), 2)
        self.assertFalse(self.b.applies)

    def test_replaced_board_is_not_written(self):
        self.rig.prepare("can")
        self.rig.apply(1, replace(self.b.cfg, can=500000))
        self.b.mac = "02:10:20:30:40:53"
        with self.assertRaisesRegex(R.CheckFailed, "身份"):
            self.rig.restore()
        self.assertEqual(len(self.b.applies), 1)

    def test_unwritten_board_is_checked_even_if_peer_needs_recovery(self):
        self.rig.prepare("can")
        self.rig.apply(1, replace(self.b.cfg, can=500000))
        replaced = bytearray(self.a.snapshot())
        replaced[57] ^= 2
        with patch.object(self.a, "snapshot", return_value=bytes(replaced)), \
                self.assertRaisesRegex(R.CheckFailed, "A 结束复核失败.*身份"):
            self.rig.restore()
        self.assertFalse(self.a.applies)
        self.assertEqual(len(self.b.applies), 2)
        self.assert_restored()

    def test_unwritten_boards_reject_invalid_temperature_and_alarm(self):
        self.rig.prepare("can")
        a, b = bytearray(self.a.snapshot()), bytearray(self.b.snapshot())
        struct.pack_into("<h", a, 66, -32768)
        b[64] |= 4
        with patch.object(self.a, "snapshot", return_value=bytes(a)), \
                patch.object(self.b, "snapshot", return_value=bytes(b)), \
                self.assertRaisesRegex(R.CheckFailed, "A 结束复核失败.*温度.*B 结束复核失败.*温度"):
            self.rig.restore()
        self.assertFalse(self.a.applies or self.b.applies)
        self.assert_restored()

    def test_unwritten_board_rechecks_rate(self):
        self.rig.prepare("can")
        with patch.object(self.a, "rate", return_value=bytes([0, 0, 16, 0])), \
                self.assertRaisesRegex(R.CheckFailed, "A 结束复核失败.*无线状态"):
            self.rig.restore()
        self.assertFalse(self.a.applies or self.b.applies)
        self.assert_restored()

    def test_retained_confirmation_is_logged_for_local_and_wireless(self):
        with patch.object(self.a, "rate", return_value=bytes([0, 0, 0x20, 0])):
            self.rig.run("check")
        status = bytes([1, 1, 1, 1, 1, 1, 0x21, 1])
        with patch.object(self.rig.ports[0], "command", return_value=status):
            self.assertEqual(self.rig.check_profiles(1), [H.RADIO_NAMES[1]] * 2)
        notices = [r.fields for r in self.rig.log.records if r.name == "变更待补确认"]
        self.assertEqual([(r["side"], r["rate_flags"]) for r in notices], [("A", 0x20), ("B", 0x21)])

    def test_retained_confirmation_does_not_relax_other_rate_checks(self):
        self.rig.prepare("can")
        for extra in (2, 4, 8, 16, 64, 128):
            with self.subTest(extra=extra):
                status = bytes([0, 0, 0x20 | extra, 0])
                with patch.object(self.rig.ports[0], "command", return_value=status), \
                        self.assertRaises(R.CheckFailed):
                    self.rig.check_local(0, self.rig.baseline[0])
                status = bytes([1, 1, 1, 1, 1, 1, 0x21 | extra, 1])
                with patch.object(self.rig.ports[0], "command", return_value=status), \
                        self.assertRaises(R.CheckFailed):
                    self.rig.check_profiles(1)

    def test_swapped_wrong_or_duplicate_can_delivery_rejected(self):
        self.rig.prepare("can")
        tx = H.CanFrame(0x123, b"Hi")
        good = ([], [tx])
        # Sequence and code are correct but routed to the wrong endpoint.
        for invalid in ("swap", "duplicate", "ack"):
            ticket = self.rig.ports[0].seq + 1
            ack = ([H.CanReceipt(ticket, 0)], [])
            rows = {"swap": [good, ack], "duplicate": [ack, ([], [tx, tx])],
                    "ack": [ack, good]}[invalid]
            with patch.object(self.rig, "capture", return_value=rows), self.assertRaises(R.CheckFailed):
                self.rig.can_send(0, [tx], status=int(invalid == "ack"))

    def test_entire_can_matrix(self):
        self.rig.run("can")
        self.assert_restored()
        self.assertEqual(self.a.stats[14] - 33, 6)
        self.assertEqual(self.b.stats[14] - 33, 6)
        self.assertEqual(self.a.stats[6] - 33, 5)
        self.assertEqual(self.b.stats[5] - 33, 1)
        self.assertEqual(self.b.stats[8] - 33, 5)
        self.assertEqual(self.b.stats[3] - 33, 38)
        self.assertEqual(self.a.stats[3] - 33, 14)

    def test_failed_send_delivering_frame_is_rejected(self):
        self.rig.prepare("can")
        tx = H.CanFrame(0x123, b"Hi")
        ticket = self.rig.ports[0].seq + 1
        failed = [H.CanReceipt(ticket, 1)]
        rows = [(failed, []), ([], [tx])]
        with patch.object(self.rig, "capture", return_value=rows), \
                self.assertRaisesRegex(R.CheckFailed, "对端 CAN 帧"):
            self.rig.can_send(0, [tx], status=1)

    def test_all_uart_paths(self):
        self.a.preset(reliable=0)
        self.b.payload_bytes = 0xfffffff0  # Exercise wraparound on both counters.
        self.rig.run("uart")
        self.assert_restored()
        for board in (self.a, self.b):
            settings = [H.C3Config.from_bytes(data) for data in board.applies[:-1]]
            self.assertEqual([c.mode for c in settings], [5] * 6 + [7])
            self.assertTrue(all(c.reliable == 1 for c in settings))

    def test_uart_rejects_identical_echo_over_wrong_path(self):
        echo = self.a.echo
        for mode in (5, 7):
            with self.subTest(mode=mode):
                def wrong_path(raw, n):
                    if self.a.active.mode == mode:
                        self.a.payload_bytes += n if mode == 7 else -n
                    return echo(raw, n)

                rig = R.Rig([H.Port(self.a), H.Port(self.b)], MAC, H.Results())
                with patch.object(self.a, "echo", side_effect=wrong_path), \
                        self.assertRaisesRegex(R.CheckFailed, f"M0{mode} 回环路径异常"):
                    rig.run("uart")
                self.assert_restored()

    def test_radio_reenter_and_active_on_both_sides(self):
        self.rig.run("radio")
        self.assertEqual(self.a.started, [(x, x) for x in (0, 1, 2, 3)])
        self.assert_restored()

    def test_radio_stale_saved_profile_rejected(self):
        # The automatic test currently runs fast, freeze the next hardware change.
        orig = self.rig.check_profiles

        def freeze_after_auto(profile):
            current = orig(profile)
            if profile == 0:
                self.b.freeze = True
            return current

        with patch.object(self.rig, "check_profiles", side_effect=freeze_after_auto):
            with self.assertRaisesRegex(R.CheckFailed, "尚未生效"):
                self.rig.run("radio")
        self.assertEqual(self.a.started, [(0, 0), (1, 0)])
        self.assert_restored()

    def test_no_false_pass_on_fallback_or_remote_loss(self):
        for payload in (bytes([3, 3, 1, 3]),
                        bytes([3, 3, 1, 3, 2, 3, 9, 3]),
                        bytes([3, 3, 1, 3, 3, 3, 3, 3])):
            with patch.object(self.rig.ports[0], "command", return_value=payload):
                with self.assertRaises(R.CheckFailed):
                    self.rig.check_profiles(3)


if __name__ == "__main__":
    unittest.main(verbosity=2)
