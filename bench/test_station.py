"""CLI smoke tests with in-memory serial ports, never the host's port inventory."""
from contextlib import nullcontext, redirect_stdout, redirect_stderr
from dataclasses import replace
import io
import json
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent))
import can_load as L
import hwlib as H
import run as R
import station as S
from test_run import Board, Clock, MAC


class StationTests(unittest.TestCase):
    def setUp(self):
        self.output = io.StringIO()
        self.enter(redirect_stdout(self.output))
        self.enter(redirect_stderr(self.output))
        self.tmp = Path(self.enter(tempfile.TemporaryDirectory()))
        self.enter(patch.object(S, "HERE", self.tmp))
        clock = Clock()
        for module in (R, H, L):
            self.enter(patch.object(module, "time", clock))
        self.a, self.b = Board(0), Board(1)
        self.a.other, self.b.other = self.b, self.a
        self.ports = [H.Port(self.a), H.Port(self.b)]
        devices = [SimpleNamespace(vid=0x303A, pid=0x1001, device="COM" + str(33-i),
                                   serial_number=mac.replace(":", "").lower())
                   for i, mac in enumerate(MAC)]
        self.inventory = self.enter(patch.object(S, "enumerate_usb", return_value=devices))
        self.connect = self.enter(patch.object(R, "connect", return_value=nullcontext(self.ports)))
        self.ids = ["--mac-a", MAC[0], "--mac-b", MAC[1]]

    def enter(self, context):
        obj = context.__enter__()
        self.addCleanup(context.__exit__, None, None, None)
        return obj

    def report(self):
        files = list((self.tmp / "reports").glob("*.json"))
        self.assertEqual(len(files), 1)
        return json.loads(files[0].read_text(encoding="utf8"))

    def test_list_filters_and_never_opens(self):
        self.inventory.return_value.extend([
            SimpleNamespace(vid=1, pid=1, device="COM9", serial_number=MAC[0]),
            SimpleNamespace(vid=0x303A, pid=0x1001, device="COM7", serial_number=None)])
        self.assertEqual(S.main(["list"]), 0)
        self.assertIn(MAC[1], self.output.getvalue())
        self.assertIn("COM7", self.output.getvalue())
        self.assertNotIn("COM9", self.output.getvalue())
        self.connect.assert_not_called()

    def test_cancel_or_ambiguous_devices(self):
        with patch("builtins.input", side_effect=["1", "2", "no"]):
            self.assertNotEqual(S.main(["can"]), 0)
        self.inventory.return_value.append(self.inventory.return_value[0])
        with patch("builtins.input", side_effect=["1", "2"]), self.assertRaises(R.CheckFailed):
            S.main(["can"])
        self.connect.assert_not_called()

    def test_config_station_report_and_cycle_validation(self):
        for board in (self.a, self.b):
            board.firmware = (0x22, 1)
            board.preset(can=500000)
        with patch("builtins.input", side_effect=["1", "2", "101"]):
            self.assertEqual(S.main(["can-config"]), 2)
        self.connect.assert_not_called()
        with patch("builtins.input", side_effect=["1", "2", "1", "OK"]):
            self.assertEqual(S.main(["can-config"]), 0)
        report = self.report()
        self.assertEqual(report["records"][-1]["name"], "can-config")
        self.assertEqual(report["summary"]["FAIL"], 0)
        self.assertEqual(len([r for r in report["records"] if r["name"] == "结束快照"]), 2)

    def test_interactive_check_uses_chosen_order_and_no_apply(self):
        self.inventory.return_value.reverse()
        with patch("builtins.input", side_effect=["2", "1", "OK"]):
            self.assertEqual(S.main(["check"]), 0)
        self.connect.assert_called_once_with(list(MAC))
        for board in (self.a, self.b):
            self.assertEqual(board.commands, [1, 2, 15, 16, 16, 16, 16, 4])
        report = self.report()
        self.assertEqual(report["summary"]["FAIL"], 0)
        self.assertEqual(report["records"][-1]["name"], "check")
        self.assertEqual(report["records"][-1]["status"], "PASS")
        baseline = [r for r in report["records"] if r["name"] == "本次基线"]
        self.assertEqual([r["mac"] for r in baseline], list(MAC))
        self.assertEqual(baseline[0]["config"]["can"], 250000)

    def test_failed_check_logs_and_leaves(self):
        with patch.object(self.b, "rate", return_value=bytes([0, 0, 16, 0])):
            self.assertEqual(S.main(["uart-load", *self.ids, "--seconds", "1"]), 1)
        self.assertFalse(self.a.applies or self.b.applies)
        self.assertEqual(self.b.commands[-1], 4)
        self.assertEqual(self.report()["records"][-1]["status"], "FAIL")

    def test_dual_preflight_history_and_64_bit_lifetime(self):
        self.b.firmware = (0x22, 0)
        self.assertEqual(S.main(["check", *self.ids]), 0)
        self.assertEqual(self.a.commands, [1, 2, 15, 16, 16, 16, 16, 4])
        self.assertEqual(self.b.commands, [1, 2, 15, 16, 16, 16, 16, 4])
        rows = [r for r in self.report()["records"] if r["name"] == "历史诊断"]
        self.assertEqual(len(rows), 2)
        r = rows[1]
        self.assertEqual((r["side"], r["boot_count"], r["lifetime_s"], r["lost_records"]),
                         ("B", 11, (1 << 33) + 1, 3))

    def test_history_failure_stops_preflight_and_leaves_config(self):
        self.a.firmware = (0x22, 0)
        for flags in (0, 3):
            self.a.history_flags = flags
            self.a.commands.clear()
            with self.subTest(flags=flags):
                self.assertEqual(S.main(["check", *self.ids]), 1)
                self.assertEqual(self.a.commands, [1, 2, 15, 16, 4])
                self.assertFalse(self.b.commands)

    def test_can_load_checks_both_unchanged_boards(self):
        for board in (self.a, self.b):
            board.preset(can=500000)
        self.assertEqual(S.main(["can-load", *self.ids, "--seconds", "1"]), 0)
        self.assertFalse(self.a.applies or self.b.applies)
        records = self.report()["records"]
        snapshots = [r for r in records if r["name"] == "结束快照"]
        self.assertEqual([r["mac"] for r in snapshots], list(MAC))
        for r in snapshots:
            self.assertFalse(r["possibly_written"] or r["config_diff"])
            self.assertEqual((r["temp_c"], r["peak_c"]), (42.1, 51.7))
            self.assertFalse(r["flags"]["temp_alarm"])
        self.assertEqual((records[-1]["name"], records[-1]["status"]), ("can-load", "PASS"))

    def test_can_load_external_change_fails_without_overwriting(self):
        for board in (self.a, self.b):
            board.preset(can=500000)
        can = self.a.can

        def external_edit(frame):
            if frame.seq == 1:
                self.a.cfg = replace(self.a.cfg, led=33)
            can(frame)

        with patch.object(self.a, "can", side_effect=external_edit):
            self.assertEqual(S.main(["can-load", *self.ids, "--seconds", "1"]), 1)
        self.assertFalse(self.a.applies or self.b.applies)
        self.assertEqual(self.a.cfg.led, 33)
        records = self.report()["records"]
        snapshots = [r for r in records if r["name"] == "结束快照"]
        self.assertEqual([r["config_diff"] for r in snapshots], [{"led": [20, 33]}, {}])
        self.assertIn("保留外部配置", records[-1]["error"])
        self.assertEqual(records[-1]["status"], "FAIL")

    def test_reject_bad_arguments_without_ports(self):
        for args in (["can", *self.ids, "--seconds", "10"],
                     ["can-load", *self.ids, "--seconds", "601"],
                     ["radio-load", *self.ids, "--seconds", "0"],
                     ["check", "--mac-a", MAC[0], "--mac-b", MAC[0]]):
            with self.assertRaises(SystemExit):
                S.main(args)
        self.connect.assert_not_called()

    def test_before_apply_baselines_on_disk_and_no_final_pass(self):
        seen = []
        original = self.a.write

        def on_write(data):
            if not seen and data[9] == H.CMD_APPLY:
                records = self.report()["records"]
                self.assertEqual(sum(r["name"] == "本次基线" for r in records), 2)
                self.assertNotEqual(records[-1]["status"], "PASS")
                seen.append(True)
            return original(data)

        with patch.object(self.a, "write", side_effect=on_write):
            self.assertEqual(S.main(["can", *self.ids]), 0)
        self.assertEqual(seen, [True])
        self.assertEqual(self.report()["records"][-1]["name"], "can")

    def test_broken_stats_fifo_is_caught_and_restored(self):
        original = self.b.write

        def only_last(data):
            if len(data) > 18 and data[9] == H.TYPE_CAN_STATS:
                return original(data[-18:]) + len(data) - 18
            return original(data)

        with patch.object(self.b, "write", side_effect=only_last):
            self.assertEqual(S.main(["can", *self.ids]), 1)
        self.assertIn("连续统计回复", self.report()["records"][-1]["error"])
        for board in (self.a, self.b):
            self.assertEqual(board.active, board.initial)

    def test_205_stops_before_command_15_or_batch(self):
        snapshot = Board.snapshot

        def older(board):
            b = bytearray(snapshot(board))
            b[70:72] = bytes((0x20, 5))
            return bytes(b)

        with patch.object(Board, "snapshot", older):
            self.assertEqual(S.main(["can", *self.ids]), 1)
        self.assertFalse(self.a.applies or self.b.applies)
        self.assertNotIn(15, self.a.commands + self.b.commands)

    def test_radio_load_rejects_unbound_board_before_write(self):
        snapshot = self.a.snapshot()
        with patch.object(self.a, "snapshot", return_value=snapshot[:58] + bytes(6) + snapshot[64:]):
            self.assertEqual(S.main(["radio-load", *self.ids]), 1)
        self.assertIn("绑定", self.report()["records"][-1]["error"])
        self.assertFalse(self.a.applies or self.b.applies)


if __name__ == "__main__":
    unittest.main()
