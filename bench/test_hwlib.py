"""纯主机单测：不导入/实例化真实 serial，不打开任何 COM 口。"""

from __future__ import annotations

import dataclasses
import json
import struct
import sys
import tempfile
import unittest
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import hwlib as H


class FakeSerial:
    def __init__(self):
        self.written = bytearray()
        self.port = "FAKE"
        self.in_waiting = 0

    def write(self, data):
        data = bytes(data)
        self.written.extend(data)
        return len(data)

    def close(self):
        pass


class FrameTests(unittest.TestCase):
    def test_frame_roundtrip_and_bitflip(self):
        raw = H.encode_frame(32, 7, b"hello")
        self.assertEqual(raw[:8], H.MAGIC)
        self.assertEqual(raw[8], 2)
        self.assertEqual(H.decode_frame(raw), H.Frame(32, 7, b"hello"))
        bad = bytearray(raw)
        bad[-1] ^= 1
        with self.assertRaises(ValueError):
            H.decode_frame(bytes(bad))
        with self.assertRaises(ValueError):
            H.decode_frame(raw[:-1])

    def test_parser_fragmented_raw_and_magic_prefix(self):
        p = H.FrameParser(transparent=True)
        frame = H.encode_frame(32, 0, b"PAYLOAD")
        raw = b"\x00\x01" + frame + H.MAGIC[:2] + b"\xff"
        # Feed byte-by-byte; magic-prefixed raw suffix must not be lost or swallow the next frame.
        got_frames, got_raw = [], bytearray()
        for b in raw + frame:
            frames, r, d = p.feed(bytes([b]))
            self.assertEqual(d, 0)
            got_frames.extend(frames)
            got_raw.extend(r)
        got_raw.extend(p.flush()[0])
        self.assertEqual(got_frames, [H.Frame(32, 0, b"PAYLOAD")] * 2)
        self.assertEqual(bytes(got_raw), b"\x00\x01" + H.MAGIC[:2] + b"\xff")

    def test_parser_protocol_discards_garbage_and_bad_crc(self):
        p = H.FrameParser(transparent=False)
        good = H.encode_frame(33, 2, b"x")
        bad = bytearray(H.encode_frame(33, 3, b"yy"))
        bad[-1] ^= 0x80
        frames, raw, disc = p.feed(b"junk" + bytes(bad) + good + b"tail")
        self.assertEqual(frames, [H.Frame(33, 2, b"x")])
        self.assertEqual(raw, b"")
        self.assertEqual(disc, len(b"junk") + len(bad) + len(b"tail"))


class HistoryTests(unittest.TestCase):
    @staticmethod
    def row(seq):
        body = struct.pack("<III16x", seq, 2, 34)
        return body + struct.pack("<I", zlib.crc32(body))

    def test_history_page_crc_cursor_and_wrap(self):
        self.assertEqual(H.history_request(2, remote=True, before=0x12345678),
                         bytes.fromhex("01 02 78 56 34 12"))
        rows = (self.row(1), self.row(0xFFFFFFFF))
        raw = struct.pack("<BBBBI", 1, 2, 2, 1, 0xFFFFFFFF) + b"".join(rows)
        page = H.parse_history_page(raw, 2, before=2)
        self.assertEqual((page.records, page.next_before, page.flags), (rows, 0xFFFFFFFF, 1))
        with self.assertRaises(ValueError):
            H.parse_history_page(raw, 2, before=1)
        for bad in (raw[:7], raw[:-1], raw + b"x", raw[:1] + b"\x01" + raw[2:],
                    raw[:4] + bytes(4) + rows[1] + rows[0], raw[:8] + rows[1] * 2,
                    raw[:8] + self.row(0) + rows[1], raw[:4] + b"\x01" + raw[5:],
                    raw[:9] + b"\x01" + raw[10:]):
            with self.subTest(data=bad), self.assertRaises(ValueError):
                H.parse_history_page(bad, 2)

    def test_history_lifetime_is_one_unpaged_snapshot(self):
        with self.assertRaises(ValueError):
            H.history_request(3, remote=2)
        for kind, before in ((0, 0), (5, 0), (1, -1), (2, 1 << 32), (4, 1)):
            with self.assertRaises(ValueError):
                H.history_request(kind, before=before)
        page = struct.pack("<BBBBI", 1, 4, 1, 1, 0) + bytes(160)
        self.assertEqual(H.parse_history_page(page, 4).records, (bytes(160),))
        for bad in (page[:-1], page[:2] + b"\x02" + page[3:], page[:4] + b"\x01" + page[5:]):
            with self.assertRaises(ValueError):
                H.parse_history_page(bad, 4)


class ConfigTests(unittest.TestCase):
    def test_config_roundtrip_and_offsets(self):
        cfg = H.local_config("M07", baud=921600, packet=1, can_listen=1, rgb=55,
                             radio="long_range", resistor=22000, reliable=1, enc=0)
        raw = cfg.pack()
        self.assertEqual(len(raw), 52)
        self.assertEqual(raw[24], 7)
        self.assertEqual(raw[25], 1)
        self.assertEqual(raw[29], 1)
        self.assertEqual(raw[30], 1)
        self.assertEqual(raw[31], 3)
        self.assertEqual(raw[34], 55)
        self.assertEqual(struct.unpack_from("<III", raw, 40), (921600, 500000, 22000))
        self.assertEqual(H.C3Config.from_bytes(raw), cfg)
        self.assertEqual(cfg.can_baud, 500000)
        self.assertTrue(cfg.can_listen)
        self.assertEqual(cfg.R_ohm, 22000)
        self.assertEqual(cfg.wireless_profile, "long_range")
        self.assertEqual(cfg.usb_mode, "protocol")

    def test_config_validation(self):
        bads = [dict(mode=0), dict(mode=8), dict(name=""), dict(name="x" * 25),
                dict(name="中" * 9), dict(bits=6), dict(stop=3), dict(parity=3),
                dict(can=123456), dict(baud=1000), dict(warn=80, protect=75),
                dict(resume=70, warn=75, protect=75), dict(led=101), dict(resistor=100)]
        for kw in bads:
            with self.subTest(kw=kw):
                with self.assertRaises(H.ConfigError):
                    H.C3Config(**kw).validate()

    def test_local_factory_modes(self):
        a = H.local_config("M05", packet=0)
        self.assertEqual((a.mode, a.usb_end, a.usb_mode), (5, 1, "raw"))
        b = H.local_config(6, can_baud=1000000, can_listen=True)
        self.assertEqual((b.mode, b.usb_mode, b.can_listen), (6, "can", True))
        with self.assertRaises(H.ConfigError):
            H.local_config("M06", packet=1)
        with self.assertRaises(H.ConfigError):
            H.local_config("M03")

    def test_wireless_configs_m03_m04(self):
        a, b = H.wireless_configs(3, usb_side="A", packet=1, baud=921600)
        self.assertEqual((a.mode, a.usb_end, a.packet, a.usb_mode), (3, 1, 1, "protocol"))
        self.assertEqual((b.mode, b.usb_end, b.packet, b.usb_mode), (3, 0, 0, "none"))
        self.assertEqual(b.baud, 921600)  # baud is the UART side's actual rate
        H.validate_dual_pair(a, b)
        with self.assertRaises(H.ConfigError):
            H.validate_dual_pair(b, dataclasses.replace(a, usb_end=0))
        H.validate_dual_pair(b, a)  # Both orientations are legal.

        a4, b4 = H.wireless_configs(4, usb_side="B")
        self.assertEqual((a4.usb_mode, b4.usb_mode), ("none", "can"))
        H.validate_dual_pair(a4, b4)
        a1, b1 = H.wireless_configs(1)
        self.assertEqual((a1.usb_end, b1.usb_end), (0, 0))
        H.validate_dual_pair(a1, b1)
        with self.assertRaises(H.ConfigError):
            H.wireless_configs(1, packet=1)
        with self.assertRaises(H.ConfigError):
            H.wireless_configs(5)

    def test_dual_validation_enc_mode(self):
        a, b = H.wireless_configs(2)
        with self.assertRaises(H.ConfigError):
            H.validate_dual_pair(a, dataclasses.replace(b, enc=0))


def make_snapshot_raw(cfg: H.C3Config, *, mac="02:00:00:00:00:11", peer="02:00:00:00:00:22",
                      flags=0xC1, rssi=-55, temp_raw=421, max_raw=517,
                      uptime=12345, rx=10, tx=20, drops=1, retry=2, errors=3, disconnects=4,
                      generation=0):
    raw = bytearray(140)
    raw[:52] = cfg.pack()
    struct.pack_into("<H", raw, 38, generation)
    st = memoryview(raw)[52:]
    st[0:6] = bytes.fromhex(mac.replace(":", ""))
    st[6:12] = bytes.fromhex(peer.replace(":", ""))
    st[12] = flags
    struct.pack_into("<bhh", st, 13, rssi, temp_raw, max_raw)
    st[18] = 0x20  # fw 2.0
    st[19] = 5
    struct.pack_into("<7I", st, 20, uptime, rx, tx, drops, retry, errors, disconnects)
    st[48] = 1
    struct.pack_into("<I", st, 49, 17)
    st[53] = 13
    struct.pack_into("<I", st, 54, 100)
    return bytes(raw)


class SnapshotTests(unittest.TestCase):
    def test_snapshot_single_and_dual(self):
        cfg = H.local_config("M07", baud=921600)
        raw = make_snapshot_raw(cfg)
        snaps = H.parse_snapshots(raw)
        s = snaps.local
        self.assertIsNone(snaps.remote)
        self.assertEqual(len(s.raw), 140)
        self.assertEqual(s.mac, "02:00:00:00:00:11")
        self.assertEqual(s.peer, "02:00:00:00:00:22")
        self.assertEqual(s.fw, "2.0.5")
        self.assertEqual((s.mode, s.baud, s.usb_mode), (7, 921600, "raw"))
        self.assertEqual(s.flags, 0xC1)
        self.assertEqual(s.flag_bits, (True, False, False, False, False, False, True, True))
        self.assertTrue(s.flag_names["synced"])
        self.assertTrue(s.synced)
        self.assertTrue(s.radio_powered)
        self.assertTrue(s.radio_on)
        self.assertFalse(s.pairing)
        self.assertEqual(s.rssi, -55)
        self.assertEqual(s.temp, 42.1)
        self.assertEqual(s.max_temp, 51.7)
        self.assertEqual(s.temps, (42.1, 51.7))
        self.assertEqual(s.uptime, 12345)
        self.assertEqual((s.rx, s.tx, s.drops, s.retry, s.errors, s.disconnects), (10, 20, 1, 2, 3, 4))
        self.assertEqual([e.name for e in s.history], ["link_down", "config_changed"])
        self.assertEqual([e.seconds for e in s.history], [17, 100])
        self.assertEqual(s.to_dict()["config"], dataclasses.asdict(cfg))

        dual = H.parse_snapshots(raw + make_snapshot_raw(cfg, mac="02:00:00:00:00:22", peer="02:00:00:00:00:11"))
        self.assertIsNotNone(dual.remote)
        self.assertEqual(dual.remote.mac, "02:00:00:00:00:22")
        self.assertEqual(dual.remote.part, "remote")
        self.assertEqual(dual.to_dict()["remote"]["mode"], 7)
        self.assertEqual(len(list(dual)), 2)

    def test_snapshot_invalid_values(self):
        cfg = H.local_config("M06")
        raw = make_snapshot_raw(cfg, flags=0x01, temp_raw=-32768, max_raw=-500, peer="00:00:00:00:00:00")
        s = H.parse_snapshots(raw).local
        self.assertIsNone(s.temp)
        self.assertIsNone(s.max_temp)
        self.assertIsNone(s.radio_on)  # bit7 ext-valid absent
        self.assertFalse(s.peer_bound)
        with self.assertRaises(ValueError):
            H.parse_snapshots(raw[:100])
        with self.assertRaises(H.ConfigError):
            H.parse_snapshots(b"\xff" * 140)

    def test_snapshot_generation_is_little_endian_metadata(self):
        cfg = H.local_config("M07", baud=921600, radio="long_range", name="测温节点-A1234567890")
        for generation in (0, 1, 0x1234, 0xFFFF):
            with self.subTest(generation=generation):
                raw = bytearray(make_snapshot_raw(cfg, generation=generation))
                snap = H.parse_snapshots(bytes(raw)).local
                self.assertEqual(raw[38:40], struct.pack("<H", generation))
                self.assertEqual(snap.generation, generation)
                self.assertEqual(snap.cfg, cfg)
                self.assertEqual(H.C3Config.from_bytes(raw[:52]), cfg)
                self.assertEqual(snap.cfg.pack(), bytes(raw[:38]) + b"\x00\x00" + bytes(raw[40:52]))
                self.assertEqual(snap.cfg.pack()[38:40], b"\x00\x00")
                self.assertEqual(snap.to_dict()["generation"], generation)


class CanTests(unittest.TestCase):
    def test_can_frame_standard_extended_rtr_roundtrip(self):
        cases = [
            H.CanFrame(0x123, b"\x01\x02\x03"),
            H.CanFrame(0x1ABCDEF, b"", ext=True),  # dlc 0 extended
            H.CanFrame(0x321, b"\xaa" * 8, ext=False),
            H.CanFrame(0x1FFFFFFF, b"\xff" * 8, ext=True),
            H.CanFrame(0x234, b"", rtr=True, dlc=5),
            H.CanFrame(0x12345678, b"", ext=True, rtr=True, dlc=8),
        ]
        for fr in cases:
            with self.subTest(fr=fr):
                body = H.encode_can_body(fr)
                back = H.CanFrame.from_body(body, seq=7)
                self.assertEqual(back.wire_key, fr.wire_key)
                self.assertEqual(back.seq, 7)
                self.assertEqual(back.flags, fr.flags)
        with self.assertRaises(ValueError):
            H.CanFrame(0x800)
        with self.assertRaises(ValueError):
            H.CanFrame(0x20000000, ext=True)
        with self.assertRaises(ValueError):
            H.CanFrame(0x123, b"\x01", dlc=2)
        with self.assertRaises(ValueError):
            H.CanFrame(0x123, b"\x01", rtr=True)
        with self.assertRaises(ValueError):
            H.CanFrame.from_body(b"\x04\x00\x00\x00\x00\x00", seq=1)  # reserved bit set
        self.assertTrue(H.CanFrame.from_body(bytes([1, 0, 0, 0, 0, 0])).ext)
        with self.assertRaises(ValueError):
            H.CanFrame.from_body(b"\x00\x02\x01\x00\x00\x00\x01")  # dlc mismatch

    def test_receipt_stats_and_delta(self):
        rec = H.parse_can_receipt(b"\x00", seq=99)
        self.assertTrue(rec.ok)
        self.assertEqual(rec.text, H.receipt_text(0))
        with self.assertRaises(ValueError):
            H.parse_can_receipt(b"", seq=1)
        before = H.CanStats(tuple(range(16)))
        after = H.CanStats(tuple((v + 1 if i in (0, 1, 3) else v) for i, v in enumerate(range(16))))
        d = H.can_stats_delta(before, after)
        self.assertTrue(d.ok)
        self.assertEqual(d.delta[0], 1)
        self.assertEqual(d.delta[3], 1)
        self.assertEqual(d.named["tx_ok"], 1)
        bad = H.CanStats(tuple((v + 1 if i in (2, 5) else v) for i, v in enumerate(range(16))))
        d2 = H.can_stats_delta(before, bad)
        self.assertFalse(d2.ok)
        self.assertEqual(d2.unexpected, {2: ("tx_fail", 1), 5: ("tx_lost", 1)})
        d3 = H.can_stats_delta(H.CanStats((0xFFFFFFFF,) + (0,) * 15), H.CanStats((0,) * 16), allowed=[0])
        self.assertEqual(d3.delta[0], 1)
        self.assertTrue(d3.ok)
        d4 = H.can_stats_delta(before, after, allowed=[])
        self.assertFalse(d4.ok)
        with self.assertRaises(ValueError):
            H.parse_can_stats(b"0" * 63)
        with self.assertRaises(ValueError):
            H.can_stats_delta(before, after, allowed=["bogus"])

    def test_test_result_44(self):
        raw = bytearray(44)
        raw[0] = 1
        struct.pack_into("<b", raw, 1, -50)
        struct.pack_into("<10I", raw, 4, 100, 98, 2, 1, 0, 5, 12, 1000, 3200000, 40)
        res = H.parse_test_result(bytes(raw))
        self.assertEqual((res.kind, res.rssi, res.tx, res.rx, res.lost, res.retries), (1, -50, 100, 98, 2, 1))
        self.assertEqual(res.disconnects, 0)
        self.assertEqual((res.rtt, res.max_rtt, res.elapsed, res.rate, res.reconnect), (5, 12, 1000, 3200000, 40))
        self.assertEqual((res.sent, res.replies, res.avg_rtt_ms, res.max_rtt_ms), (100, 98, 5, 12))
        self.assertEqual((res.elapsed_ms, res.bytes_per_second, res.reconnect_ms), (1000, 3200000, 40))
        self.assertTrue(res.is_distance)
        self.assertEqual(res.to_dict()["tx"], 100)
        with self.assertRaises(ValueError):
            H.parse_test_result(bytes(raw[:43]))


class TransferAndResultsTests(unittest.TestCase):
    def test_transfer_first_diff(self):
        self.assertIsNone(H.first_diff(b"abc", b"abc"))
        self.assertEqual(H.first_diff(b"abc", b"axc"), 1)
        self.assertEqual(H.first_diff(b"abc", b"ab"), 2)
        self.assertEqual(H.first_diff(b"ab", b"abc"), 2)
        r = H.TransferResult(sent=b"abc", expected=b"abc", received=b"ab", matched=False, timeout=1,
                             extra_grace=0, send_ms=0, receive_ms=0, elapsed_ms=0)
        self.assertEqual((r.missing_len, r.extra_len, r.first_diff), (1, 0, 2))
        self.assertFalse(r.ok)
        r2 = H.TransferResult(b"a", b"a", b"ab", False, 1, 0, 0, 0, 0)
        self.assertEqual((r2.extra, r2.extra_len), (b"b", 1))

    def test_results_files(self):
        with tempfile.TemporaryDirectory() as td:
            jl = Path(td) / "r.jsonl"
            js = Path(td) / "nested" / "r.json"
            with H.Results("t", jsonl_path=jl, json_path=js) as res:
                res.check("equal", b"a" == b"a", n=3)
                res.check("bytes", False, b=b"\x00\x01")
                res.skip("not-applicable", reason="mode")
                res.info("note", obj=H.CanFrame(0x123, b"\x01"))
            lines = jl.read_text(encoding="utf-8").splitlines()
            self.assertEqual(len(lines), 4)
            first = json.loads(lines[0])
            self.assertEqual((first["status"], first["name"], first["n"]), ("PASS", "equal", 3))
            second = json.loads(lines[1])
            self.assertEqual((second["status"], second["b"]), ("FAIL", "hex:0001"))
            obj = json.loads(js.read_text(encoding="utf-8"))
            self.assertEqual(obj["summary"], {"PASS": 1, "FAIL": 1, "SKIP": 1, "INFO": 1})
            self.assertEqual(len(obj["records"]), 4)


class PortHostTests(unittest.TestCase):
    def test_packet_send_and_dispatch(self):
        fake = FakeSerial()
        p = H.Port(fake)
        p.set_wire_mode("packet")
        n = p.send_bytes(b"x" * 1900, chunk_size=900)
        self.assertEqual(n, 1900)
        frames, offset = [], 0
        raw = bytes(fake.written)
        while offset < len(raw):
            # Decode actual length from header
            nbody = struct.unpack_from("<H", raw, offset + 12)[0]
            total = 14 + nbody + 4
            frames.append(H.decode_frame(raw[offset:offset + total]))
            offset += total
        self.assertEqual(offset, len(raw))
        self.assertEqual([f.type for f in frames], [32, 32, 32])
        self.assertEqual([len(f.body) for f in frames], [900, 900, 100])
        self.assertTrue(all(f.seq == 0 for f in frames))

        # Inbound: type32 payload → data_buf; type33 → CanFrame; type34 → receipt; type35 → stats.
        cf = H.CanFrame(0x123, b"\x01\x02", ext=False)
        stats_body = struct.pack("<16I", *range(16))
        incoming = (H.encode_frame(32, 0, b"ABC") + H.encode_frame(33, 9, cf.encode_body()) +
                    H.encode_frame(34, 9, b"\x00") + H.encode_frame(35, 5, stats_body) +
                    H.encode_frame(33, 0, H.CanFrame(0x321, b"", rtr=True, dlc=2).encode_body()))
        p.feed(incoming)
        self.assertEqual(p.take_data(), b"ABC")
        got = p.drain_can_frames()
        self.assertEqual(len(got), 2)
        self.assertEqual(got[0].seq, 9)
        self.assertEqual(got[0].data, b"\x01\x02")
        self.assertTrue(got[1].rtr)
        self.assertEqual(got[1].dlc, 2)
        recs = p.drain_can_receipts()
        self.assertEqual([(r.seq, r.code) for r in recs], [(9, 0)])
        st = p.drain_can_stats()
        self.assertEqual(st[0].seq, 5)
        self.assertEqual(st[0].values, tuple(range(16)))

    def test_raw_send_and_exchange_no_thread(self):
        fake = FakeSerial()
        p = H.Port(fake)
        self.assertEqual(p.wire_mode, "raw")
        # Directly seed inbound data as the serial reader would: exchange should match.
        p.feed(b"hello")
        res = p.exchange(b"hello", expected=b"hello", timeout=0.05, extra_grace=0)
        self.assertTrue(res.matched, res.to_dict())
        self.assertEqual(bytes(fake.written), b"hello")
        self.assertEqual(res.received, b"hello")
        # Short expectation with missing bytes should return non-match, not hang.
        p.feed(b"he")
        res2 = p.exchange(b"xyz", expected=b"xyz", timeout=0.02, extra_grace=0)
        self.assertFalse(res2.matched)
        self.assertEqual(res2.received, b"he")
        self.assertEqual((res2.missing_len, res2.extra_len, res2.first_diff), (1, 0, 0))

    def test_raw_vs_packet_wire_mode_and_none(self):
        p = H.Port(FakeSerial())
        p.set_wire_mode("raw", parse=False)
        self.assertEqual((p.wire_mode, p.rx_mode), ("raw", "raw"))
        # In strict raw, raw bytes that look like a frame must stay raw.
        f = H.encode_frame(32, 0, b"Z")
        p.feed(f)
        self.assertEqual(p.take_data(), f)
        with self.assertRaises(H.ProtocolModeError):
            p.command(H.CMD_READ)
        p.set_rx_mode("auto")
        p.feed(f)
        self.assertEqual(p.take_data(), b"Z")
        self.assertEqual(p.frames_rx, 1)

        p2 = H.Port(FakeSerial())
        p2.set_wire_mode("none")
        self.assertEqual(p2.rx_mode, "auto")
        with self.assertRaises(H.ProtocolModeError):
            p2.send_bytes(b"x")
        p2.set_wire_mode("can")
        self.assertEqual(p2.rx_mode, "protocol")

    def test_send_can_seq_modes(self):
        fake = FakeSerial()
        p = H.Port(fake)
        p.set_wire_mode("can")
        f = H.CanFrame(0x123, b"\x01\x02")
        seq0 = p.send_can(f, receipt=False)
        self.assertEqual(seq0, 0)
        with self.assertRaises(ValueError):
            p.send_can(f, receipt=False, seq=5)
        seq1 = p.send_can(f, receipt=True)
        seq2 = p.send_can(f, receipt=True)
        self.assertEqual((seq1, seq2), (1, 2))
        raw = bytes(fake.written)
        frames, off = [], 0
        while off < len(raw):
            nbody = struct.unpack_from("<H", raw, off + 12)[0]
            fr = H.decode_frame(raw[off:off + 14 + nbody + 4])
            frames.append(fr)
            off += 14 + nbody + 4
        self.assertEqual([fr.type for fr in frames], [33, 33, 33])
        self.assertEqual([fr.seq for fr in frames], [0, 1, 2])
        sent = p.can_in  # unused; prove queues separate
        self.assertEqual(len(sent), 0)
        # Feed receipt for seq2 and ensure wait returns it immediately.
        p.feed(H.encode_frame(34, 2, b"\x05"))
        receipt = p.wait_can_receipt(2, timeout=0.01)
        self.assertEqual((receipt.seq, receipt.code), (2, 5))
        self.assertEqual(receipt.text, H.receipt_text(5))


if __name__ == "__main__":
    unittest.main(verbosity=2)
